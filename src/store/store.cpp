/// @file
/// @brief Centurion's store: location, migration, identity, the plan record, the gate and steering records,
/// the spec record, and the actors and their action grants.
module;

#include <sqlite3.h>

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

module centurion.store;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.store.sqlite;

namespace centurion::store {

namespace sqlite = engine::store::sqlite;
namespace json   = engine::json;

namespace {

constexpr std::size_t max_identifier_bytes = 128;

auto invalid(std::string message) -> std::unexpected<error> {
  return std::unexpected(error(error_code::invalid_input, std::move(message)));
}

auto storage(sqlite::error const& failure) -> error {
  return error(error_code::storage, std::string{failure.message()});
}

auto from_migrator(sqlite::error const& failure) -> error {
  switch (failure.code()) {
  case sqlite::error_code::checksum_mismatch:
  case sqlite::error_code::missing_migration:
    return error(error_code::version_skew, std::format("store written by a newer centurion: {}", failure.message()));
  default:
    return error(error_code::migration_failed, std::string{failure.message()});
  }
}

auto is_skew(sqlite::error const& failure) -> bool {
  return failure.code() == sqlite::error_code::checksum_mismatch || failure.code() == sqlite::error_code::missing_migration;
}

/// Whether a failure says the database was busy or locked, which waiting can cure.
auto lock_failure(std::string_view message) -> bool {
  return message.contains("locked") || message.contains("busy");
}

auto absolute_path(std::filesystem::path const& path) -> std::filesystem::path {
  return std::filesystem::absolute(path).lexically_normal();
}

/// Opens a connection. Switching a fresh file to WAL needs a lock that SQLite's busy timeout does not wait for, so
/// openers of one new file can fail with "database is locked"; that failure, and only that, is retried for a second.
auto open_connection(sqlite::options const& options) -> std::expected<database, sqlite::error> {
  constexpr auto attempts = 100;
  for (auto attempt = 1;; ++attempt) {
    auto opened = database::open(options);
    if (opened || attempt == attempts) {
      return opened;
    }
    auto const message = opened.error().message();
    if (!lock_failure(message)) {
      return opened;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
}

// ---------------------------------------------------------------------------
// Validation

auto blank(std::string_view text) -> bool {
  return text.find_first_not_of(" \t\n\v\f\r") == std::string_view::npos;
}

/// Why @p text is not 1..max bytes of UTF-8 without control characters (a single line, or with newlines and tabs).
auto text_problem(std::string_view text, std::size_t max, bool multiline) -> std::optional<std::string> {
  if (text.empty() || text.size() > max) {
    return std::format("must be 1 to {} bytes", max);
  }
  if (!sqlite::valid_utf8(text)) {
    return "must be UTF-8";
  }
  for (auto const character : text) {
    auto const byte    = static_cast<unsigned char>(character);
    auto const allowed = multiline && (byte == '\t' || byte == '\n');
    if ((byte < 0x20 || byte == 0x7f) && !allowed) {
      return multiline ? "must not hold a control character" : "must be one line without control characters";
    }
  }
  if (blank(text)) {
    return "must not be blank";
  }
  return std::nullopt;
}

auto id_problem(std::string_view text) -> std::optional<std::string> {
  auto const alphanumeric = [](char character) {
    return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9');
  };
  auto const inner = [&](char character) { return alphanumeric(character) || character == '_' || character == '-'; };
  if (text.empty() || text.size() > 32 || !alphanumeric(text.front()) || !std::ranges::all_of(text, inner)) {
    return "must be 1 to 32 characters of a-z, 0-9, '_' and '-', starting with a letter or digit";
  }
  return std::nullopt;
}

auto run_identifier_problem(std::string_view text) -> std::optional<std::string> {
  if (text.empty() || text.size() > max_identifier_bytes || !sqlite::valid_utf8(text)) {
    return std::format("must be 1 to {} bytes of UTF-8", max_identifier_bytes);
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Serialization

auto write_paths(json::writer& out, plan_step const& step) -> void {
  out.begin_array();
  for (auto const& path : step.paths_) {
    out.value(std::string_view{path});
  }
  out.end_array();
}

auto write_checks(json::writer& out, plan_step const& step) -> void {
  out.begin_array();
  for (auto const& check : step.checks_) {
    out.begin_object().key("name").value(std::string_view{check.name_}).key("argv").begin_array();
    for (auto const& word : check.argv_) {
      out.value(std::string_view{word});
    }
    out.end_array().end_object();
  }
  out.end_array();
}

auto text_of(json::writer& out) -> std::string {
  return out.finish().value_or(std::string{});
}

auto paths_text(plan_step const& step) -> std::string {
  json::writer out;
  write_paths(out, step);
  return text_of(out);
}

auto checks_text(plan_step const& step) -> std::string {
  json::writer out;
  write_checks(out, step);
  return text_of(out);
}

// ---------------------------------------------------------------------------
// Statements

/// A bound value: text, an integer, a real number, or NULL (`std::monostate`).
using argument = std::variant<std::monostate, std::string_view, std::int64_t, double>;

/// Text, or NULL when @p value is empty.
auto nullable(std::optional<std::string> const& value) -> argument {
  return value ? argument{std::string_view{*value}} : argument{std::monostate{}};
}

/// Prepares @p sql and binds @p arguments in order.
auto prepare(sqlite3* connection, sqlite::statement& statement, std::string_view sql, std::span<argument const> arguments,
             std::string_view context) -> std::expected<void, sqlite::error> {
  if (auto prepared = statement.prepare(connection, sql); !prepared) {
    return prepared;
  }
  auto index = 1;
  for (auto const& value : arguments) {
    if (auto const* text = std::get_if<std::string_view>(&value)) {
      if (auto bound = sqlite::bind_text(connection, statement.get(), index, *text, context); !bound) {
        return bound;
      }
    } else if (auto const* number = std::get_if<std::int64_t>(&value)) {
      if (sqlite3_bind_int64(statement.get(), index, *number) != SQLITE_OK) {
        return std::unexpected(sqlite::sqlite_error(connection, context));
      }
    } else if (auto const* real = std::get_if<double>(&value)) {
      if (sqlite3_bind_double(statement.get(), index, *real) != SQLITE_OK) {
        return std::unexpected(sqlite::sqlite_error(connection, context));
      }
    } else if (sqlite3_bind_null(statement.get(), index) != SQLITE_OK) {
      return std::unexpected(sqlite::sqlite_error(connection, context));
    }
    ++index;
  }
  return {};
}

/// Runs a statement that returns no rows.
auto execute(sqlite3* connection, std::string_view sql, std::initializer_list<argument> arguments, std::string_view context)
    -> std::expected<void, sqlite::error> {
  sqlite::statement statement;
  if (auto prepared =
          prepare(connection, statement, sql, std::span<argument const>{arguments.begin(), arguments.size()}, context);
      !prepared) {
    return prepared;
  }
  auto const code = sqlite3_step(statement.get());
  if (code == SQLITE_DONE) {
    return {};
  }
  return std::unexpected(sqlite::constraint_error(connection, context));
}

auto column_text(sqlite3_stmt* row, int column) -> std::string {
  auto const* text = sqlite3_column_text(row, column);
  return text == nullptr
             ? std::string{}
             : std::string{reinterpret_cast<char const*>(text), static_cast<std::size_t>(sqlite3_column_bytes(row, column))};
}

auto is_null(sqlite3_stmt* row, int column) -> bool {
  return sqlite3_column_type(row, column) == SQLITE_NULL;
}

auto optional_text(sqlite3_stmt* row, int column) -> std::optional<std::string> {
  if (is_null(row, column)) {
    return std::nullopt;
  }
  return column_text(row, column);
}

/// Runs a query and calls @p each with the statement for every row.
template <typename Each>
auto select(sqlite3* connection, std::string_view sql, std::initializer_list<argument> arguments, std::string_view context,
            Each&& each) -> std::expected<void, error> {
  sqlite::statement statement;
  if (auto prepared =
          prepare(connection, statement, sql, std::span<argument const>{arguments.begin(), arguments.size()}, context);
      !prepared) {
    return std::unexpected(storage(prepared.error()));
  }
  for (auto code = sqlite3_step(statement.get()); code != SQLITE_DONE; code = sqlite3_step(statement.get())) {
    if (code != SQLITE_ROW) {
      return std::unexpected(storage(sqlite::sqlite_error(connection, context)));
    }
    each(statement.get());
  }
  return {};
}

/// Whether the file has a table named @p name. A reader asks before it reads a table that a migration it may not have
/// applied adds.
auto has_table(sqlite3* connection, std::string_view name) -> std::expected<bool, error> {
  auto found = false;
  if (auto read = select(connection, "select 1 from sqlite_master where type = 'table' and name = ?1", {name}, "look for a table",
                         [&](sqlite3_stmt*) { found = true; });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  return found;
}

auto has_column(sqlite3* connection, std::string_view table, std::string_view column) -> std::expected<bool, error> {
  auto found = false;
  if (auto read = select(connection, "select 1 from pragma_table_info(?1) where name = ?2", {table, column}, "look for a column",
                         [&](sqlite3_stmt*) { found = true; });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  return found;
}

auto string_list(json::value const& element) -> std::expected<std::vector<std::string>, error> {
  auto array = element.get_array();
  if (!array) {
    return std::unexpected(error(error_code::storage, "a stored list is not an array"));
  }
  std::vector<std::string> list;
  for (auto const item : *array) {
    auto text = item.get<std::string>();
    if (!text) {
      return std::unexpected(error(error_code::storage, "a stored list holds a non-string"));
    }
    list.push_back(std::move(*text));
  }
  return list;
}

auto read_checks(std::string_view text) -> std::expected<std::vector<plan_check>, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return std::unexpected(error(error_code::storage, "a stored checks list is not JSON"));
  }
  auto array = document->root().get_array();
  if (!array) {
    return std::unexpected(error(error_code::storage, "a stored checks list is not an array"));
  }
  std::vector<plan_check> checks;
  for (auto const item : *array) {
    auto name = item.at_key("name").and_then([](json::value const& value) { return value.get<std::string>(); });
    auto argv = item.at_key("argv").transform_error(
        [](json::error const&) { return error(error_code::storage, "a stored check has no argv"); });
    if (!name || !argv) {
      return std::unexpected(error(error_code::storage, "a stored check is malformed"));
    }
    auto words = string_list(*argv);
    if (!words) {
      return std::unexpected(std::move(words.error()));
    }
    checks.push_back(plan_check{.name_ = std::move(*name), .argv_ = std::move(*words)});
  }
  return checks;
}

auto read_paths(std::string_view text) -> std::expected<std::vector<std::string>, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return std::unexpected(error(error_code::storage, "a stored paths list is not JSON"));
  }
  return string_list(document->root());
}

auto now_ms() -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

/// Why @p text is not 1..max bytes of UTF-8 without control characters; the caller's identifiers, keys and names.
auto token_problem(std::string_view text, std::size_t max) -> std::optional<std::string> {
  if (text.empty() || text.size() > max || !sqlite::valid_utf8(text)) {
    return std::format("must be 1 to {} bytes of UTF-8", max);
  }
  auto const control = [](char c) { return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f; };
  if (std::ranges::any_of(text, control)) {
    return "must not hold a control character";
  }
  return std::nullopt;
}

auto name_problem(std::string_view text) -> std::optional<std::string> {
  auto const allowed = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  };
  if (text.empty() || text.size() > 64 || !std::ranges::all_of(text, allowed)) {
    return "must be 1 to 64 characters of a-z, 0-9, '.', '_' and '-'";
  }
  return std::nullopt;
}

auto table_missing(sqlite3* connection, std::string_view table) -> std::expected<bool, error> {
  sqlite::statement statement;
  auto const        arguments = std::array<argument, 1>{table};
  if (auto prepared = prepare(connection, statement, "select 1 from sqlite_master where type = 'table' and name = ?1", arguments,
                              "look for a table");
      !prepared) {
    return std::unexpected(storage(prepared.error()));
  }
  auto const code = sqlite3_step(statement.get());
  if (code == SQLITE_ROW) {
    return false;
  }
  if (code != SQLITE_DONE) {
    return std::unexpected(storage(sqlite::sqlite_error(connection, "look for a table")));
  }
  return true;
}

/// Whether @p table has a column @p column: a store written before a migration added it does not.
auto column_present(sqlite3* connection, std::string_view table, std::string_view column) -> std::expected<bool, error> {
  sqlite::statement statement;
  auto const        arguments = std::array<argument, 2>{table, column};
  if (auto prepared =
          prepare(connection, statement, "select 1 from pragma_table_info(?1) where name = ?2", arguments, "look for a column");
      !prepared) {
    return std::unexpected(storage(prepared.error()));
  }
  auto const code = sqlite3_step(statement.get());
  if (code != SQLITE_ROW && code != SQLITE_DONE) {
    return std::unexpected(storage(sqlite::sqlite_error(connection, "look for a column")));
  }
  return code == SQLITE_ROW;
}

auto handle_of(database& target) -> std::expected<sqlite3*, error> {
  auto* const connection = target.native_handle();
  if (connection == nullptr) {
    return std::unexpected(error(error_code::store_unavailable, "the store is closed"));
  }
  return connection;
}

/// Runs a query and maps each row; the first column of a `select` is column 0.
template <typename Row, typename Map>
auto query_rows(sqlite3* connection, std::string_view sql, std::initializer_list<argument> arguments, std::string_view context,
                Map&& map) -> std::expected<std::vector<Row>, error> {
  sqlite::statement statement;
  if (auto prepared =
          prepare(connection, statement, sql, std::span<argument const>{arguments.begin(), arguments.size()}, context);
      !prepared) {
    return std::unexpected(storage(prepared.error()));
  }
  std::vector<Row> rows;
  for (auto code = sqlite3_step(statement.get()); code != SQLITE_DONE; code = sqlite3_step(statement.get())) {
    if (code != SQLITE_ROW) {
      return std::unexpected(storage(sqlite::sqlite_error(connection, context)));
    }
    auto row = map(statement.get());
    if (!row) {
      return std::unexpected(std::move(row.error()));
    }
    rows.push_back(std::move(*row));
  }
  return rows;
}

/// Like `query_rows`, for a table a store written before it existed lacks: such a table has no rows.
template <typename Row, typename Map>
auto query_rows_in(sqlite3* connection, std::string_view table, std::string_view sql, std::initializer_list<argument> arguments,
                   std::string_view context, Map&& map) -> std::expected<std::vector<Row>, error> {
  auto const absent = table_missing(connection, table);
  if (!absent) {
    return std::unexpected(absent.error());
  }
  if (*absent) {
    return std::vector<Row>{};
  }
  return query_rows<Row>(connection, sql, arguments, context, std::forward<Map>(map));
}

template <typename Row> auto first_of(std::expected<std::vector<Row>, error> rows) -> std::expected<std::optional<Row>, error> {
  if (!rows) {
    return std::unexpected(std::move(rows.error()));
  }
  if (rows->empty()) {
    return std::optional<Row>{};
  }
  return std::optional<Row>{std::move(rows->front())};
}

auto text_row(sqlite3_stmt* row) -> std::expected<std::string, error> {
  return column_text(row, 0);
}

/// The digest stored in the row @p sql selects, if there is one.
auto find_digest(sqlite3* connection, std::string_view sql, std::initializer_list<argument> arguments, std::string_view context)
    -> std::expected<std::optional<std::string>, error> {
  return first_of(query_rows<std::string>(connection, sql, arguments, context, text_row));
}

auto string_list_text(std::vector<std::string> const& list) -> std::string {
  json::writer out;
  out.begin_array();
  for (auto const& item : list) {
    out.value(std::string_view{item});
  }
  out.end_array();
  return text_of(out);
}

auto answers_of(std::string_view text) -> std::expected<std::vector<std::string>, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return std::unexpected(error(error_code::storage, "a stored answers list is not JSON"));
  }
  return string_list(document->root());
}

constexpr auto start_gate_key = std::string_view{"start.grants"};

auto gate_key_problem(std::string_view key) -> std::optional<std::string> {
  auto const numbered = [](std::string_view digits) {
    return !digits.empty() && digits.size() <= 6 && std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; });
  };
  constexpr auto phase = std::string_view{"phase-"};
  constexpr auto gate  = std::string_view{".gate-"};
  if (key.starts_with(phase)) {
    auto const rest = key.substr(phase.size());
    auto const dot  = rest.find(gate);
    if (dot != std::string_view::npos && numbered(rest.substr(0, dot)) && numbered(rest.substr(dot + gate.size()))) {
      return std::nullopt;
    }
  }
  return "must be phase-N.gate-M with whole numbers of up to 6 digits";
}

/// The checks every gate-keyed write makes on its identity.
auto check_gate_identity(std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key)
    -> std::expected<void, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("run id {}", *problem)));
  }
  if (auto problem = token_problem(gate_run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("gate run id {}", *problem)));
  }
  // Besides a workflow's gates, the host records the question a held start waits with. No workflow writes it: a
  // capability checks a key with `validate_gate_key` first.
  if (auto problem = gate_key == start_gate_key ? std::nullopt : gate_key_problem(gate_key)) {
    return std::unexpected(error(error_code::invalid_input, std::format("gate key {}", *problem)));
  }
  return {};
}

auto conflict(std::string_view what, std::string_view where) -> std::unexpected<error> {
  return std::unexpected(
      error(error_code::record_conflict, std::format("{} of {} is already recorded with different content", what, where)));
}

auto digest_of(std::string_view text) -> std::string {
  return engine::crypto::sha256_hex(text);
}

/// The versions the migrator knows and whether each is applied, read without creating the version table.
auto read_versions(database& target) -> std::expected<std::vector<sqlite::migration_status>, error> {
  static auto const set = sqlite::migrator::from_files(detail::embedded_migration_files(), "centurion store migrations",
                                                       std::string{migrations_table});
  if (!set) {
    return std::unexpected(from_migrator(set.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto const absent = table_missing(*connection, migrations_table);
  if (!absent) {
    return std::unexpected(absent.error());
  }
  if (*absent) {
    // Nothing is applied. The migrator would create the version table to say so; a reader does not.
    auto none = std::vector<sqlite::migration_status>{};
    for (auto const& file : detail::embedded_migration_files()) {
      if (file.name_.ends_with(".up.sql")) {
        none.push_back(sqlite::migration_status{.version_ = 0, .description_ = std::string{file.name_}, .applied_ = false});
      }
    }
    return none;
  }
  auto status = set->status(target);
  if (!status) {
    return std::unexpected(from_migrator(status.error()));
  }
  return std::move(*status);
}

/// The engine database the store names, empty when it names none (the table or the row is missing).
auto stored_identity(sqlite3* connection) -> std::expected<std::string, error> {
  auto rows = query_rows_in<std::string>(connection, "store_identity", "select engine_database from store_identity where id = 1",
                                         {}, "read the store's identity", text_row);
  if (!rows) {
    return std::unexpected(std::move(rows.error()));
  }
  return rows->empty() ? std::string{} : rows->front();
}

auto mismatch(std::string_view stored, std::string_view wanted) -> std::string {
  // As one word of a shell command, so that the line can be copied.
  auto word = std::string{wanted};
  if (word.find_first_of(" \t'\"\\$`;&|<>()*?[]{}#~!") != std::string::npos) {
    for (auto at = word.find('\''); at != std::string::npos; at = word.find('\'', at + 4)) {
      word.replace(at, 1, "'\\''");
    }
    word = "'" + word + "'";
  }
  return std::format("the store belongs to the engine database {}, not {}; if they were moved or copied, run "
                     "`centurion --database {} db rejoin --check`",
                     stored, wanted, word);
}

/// Centurion's store logs: opened, migrated from and to a version, or failed to open. A record
/// names no file path.
constexpr engine::log::logger store_log{"centurion.store"};

/// The highest applied version, 0 when none is.
auto applied_version(std::span<sqlite::migration_status const> versions) -> std::int64_t {
  auto highest = std::int64_t{0};
  for (auto const& each : versions) {
    if (each.applied_) {
      highest = std::max(highest, static_cast<std::int64_t>(each.version_));
    }
  }
  return highest;
}

} // namespace

auto code_name(error_code code) -> std::string_view {
  switch (code) {
  case error_code::invalid_input:
    return "invalid_input";
  case error_code::record_conflict:
    return "record_conflict";
  case error_code::too_many_batches:
    return "too_many_batches";
  case error_code::ambiguous_conductor:
    return "ambiguous_conductor";
  case error_code::store_unavailable:
    return "store_unavailable";
  case error_code::version_skew:
    return "version_skew";
  case error_code::migration_failed:
    return "migration_failed";
  case error_code::storage:
    return "storage";
  case error_code::store_mismatch:
    return "store_mismatch";
  case error_code::migration_required:
    return "migration_required";
  case error_code::actor_not_found:
    return "actor_not_found";
  case error_code::not_granted:
    return "not_granted";
  case error_code::daemon_serves:
    return "daemon_serves";
  case error_code::publication_not_shown:
    return "publication_not_shown";
  }
  return "unknown";
}

// ---------------------------------------------------------------------------
// Location

auto location(std::filesystem::path const& engine_database, std::string_view configured) -> std::optional<std::filesystem::path> {
  if (!configured.empty()) {
    return absolute_path(std::filesystem::path{std::string{configured}});
  }
  auto const text = engine_database.string();
  if (text.empty() || text == ":memory:" || text.starts_with("file:")) {
    return std::nullopt;
  }
  auto const full = absolute_path(engine_database);
  return full.parent_path() / std::format("{}-store.db", full.stem().string());
}

auto environment_location(std::filesystem::path const& engine_database) -> std::optional<std::filesystem::path> {
  auto const* value = std::getenv(std::string{location_variable}.c_str());
  return location(engine_database, value == nullptr ? std::string_view{} : std::string_view{value});
}

// ---------------------------------------------------------------------------
// Opening and migrating

auto migration_files() -> std::span<engine::store::sqlite::migration_file const> {
  return detail::embedded_migration_files();
}

auto migrate(database& target) -> std::expected<void, error> {
  static auto const set = sqlite::migrator::from_files(detail::embedded_migration_files(), "centurion store migrations",
                                                       std::string{migrations_table});
  if (!set) {
    return std::unexpected(from_migrator(set.error()));
  }
  // Openers of a fresh file race: each migration is its own transaction, so another opener can apply the one this
  // opener is about to run (its script then fails on tables that exist) or hold the write lock for longer than the busy
  // timeout. Only those failures are retried: one that happens while another opener moved the version table (more versions
  // are applied than before the attempt) and one that says the database is busy or locked. The migrator is run again,
  // re-reading the version table, until every migration shows applied or the deadline passes. Anything else (a script
  // error, an I/O error, a store that may not be written) cannot be cured by waiting and ends the call at once. Skew is
  // final and is never retried.
  constexpr auto deadline = std::chrono::seconds{30};
  auto const     give_up  = std::chrono::steady_clock::now() + deadline;
  auto const     from     = [&]() -> std::int64_t {
    auto status = set->status(target);
    return status ? applied_version(*status) : 0;
  }();
  auto       attempts = 0;
  auto       last     = std::string{};
  auto const applied  = [&]() -> std::optional<std::size_t> {
    auto status = set->status(target);
    if (!status) {
      return std::nullopt;
    }
    return static_cast<std::size_t>(std::ranges::count_if(*status, [](auto const& migration) { return migration.applied_; }));
  };
  for (;;) {
    ++attempts;
    auto const before = applied();
    auto       ran    = set->run(target);
    if (!ran && is_skew(ran.error())) {
      return std::unexpected(from_migrator(ran.error()));
    }
    auto retry = false;
    if (!ran) {
      last = std::string{ran.error().message()};
      // A version applied since the attempt began means another opener won the race the script lost.
      auto const after = applied();
      retry            = lock_failure(last) || (before && after && *after > *before);
    }
    // Success is what the version table says, not what this opener did: the others may have applied the rest.
    auto status = set->status(target);
    if (status) {
      auto const missing = std::ranges::find_if(*status, [](auto const& migration) { return !migration.applied_; });
      if (missing == status->end()) {
        if (auto const to = applied_version(*status); to != from) {
          store_log.info("store migrated", {{"from_version", from}, {"to_version", to}, {"attempts", attempts}});
        }
        return {};
      }
      if (ran) {
        last  = std::format("migration {} is not applied after a run that reported success", missing->version_);
        retry = true;
      }
    } else if (is_skew(status.error())) {
      return std::unexpected(from_migrator(status.error()));
    } else {
      last  = std::string{status.error().message()};
      retry = retry || lock_failure(last);
    }
    if (!retry) {
      return std::unexpected(
          error(error_code::migration_failed,
                std::format("the store could not be migrated (attempt {}, no other opener made progress): {}", attempts, last)));
    }
    if (std::chrono::steady_clock::now() >= give_up) {
      return std::unexpected(error(error_code::migration_failed,
                                   std::format("the store did not finish migrating after {} attempts in {} seconds: {}", attempts,
                                               deadline.count(), last)));
    }
    // A short, uneven pause keeps openers that lost together from colliding again.
    std::this_thread::sleep_for(std::chrono::milliseconds{1 + (attempts * 7) % 23});
  }
}

auto identity_of(std::filesystem::path const& engine_database) -> std::string {
  auto const text = engine_database.string();
  if (text.empty()) {
    return ":memory:";
  }
  if (text == ":memory:" || text.starts_with("file:")) {
    return text;
  }
  auto failure  = std::error_code{};
  auto resolved = std::filesystem::weakly_canonical(std::filesystem::absolute(engine_database), failure);
  return (failure ? absolute_path(engine_database) : resolved).string();
}

namespace {

auto open_writer_unlogged(std::filesystem::path const& path, std::string_view identity, migration_mode mode)
    -> std::expected<database, error> {
  if (auto problem = token_problem(identity, 4096)) {
    return invalid(std::format("identity {}", *problem));
  }
  if (mode == migration_mode::require) {
    auto failure = std::error_code{};
    if (!std::filesystem::exists(path, failure) && !failure) {
      return std::unexpected(error(
          error_code::migration_required,
          std::format("the store {} does not exist and a daemon serves the database: restart centurion serve", path.string())));
    }
  } else {
    auto const descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (descriptor >= 0) {
      ::close(descriptor);
    } else if (errno != EEXIST) {
      return std::unexpected(error(error_code::store_unavailable,
                                   std::format("cannot create the store {}: {}", path.string(), std::strerror(errno))));
    }
  }
  auto opened = open_connection(sqlite::options{.path_ = path, .create_ = true});
  if (!opened) {
    return std::unexpected(error(error_code::store_unavailable, std::string{opened.error().message()}));
  }
  auto* const connection = opened->native_handle();
  // A store that names another engine database is refused before anything changes in it.
  auto before = stored_identity(connection);
  if (!before) {
    return std::unexpected(std::move(before.error()));
  }
  if (!before->empty() && *before != identity) {
    return std::unexpected(error(error_code::store_mismatch, mismatch(*before, identity)));
  }
  if (mode == migration_mode::apply) {
    if (auto migrated = migrate(*opened); !migrated) {
      return std::unexpected(std::move(migrated.error()));
    }
  } else {
    auto versions = read_versions(*opened);
    if (!versions) {
      return std::unexpected(std::move(versions.error()));
    }
    if (std::ranges::any_of(*versions, [](auto const& version) { return !version.applied_; })) {
      return std::unexpected(error(error_code::migration_required,
                                   "the store is not at this version and a daemon serves the database: restart centurion serve"));
    }
  }
  if (auto inserted = execute(connection, "insert or ignore into store_identity (id, engine_database) values (1, ?1)", {identity},
                              "record the store's identity");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  auto after = stored_identity(connection);
  if (!after) {
    return std::unexpected(std::move(after.error()));
  }
  if (*after != identity) {
    return std::unexpected(error(error_code::store_mismatch, mismatch(*after, identity)));
  }
  return std::move(*opened);
}

} // namespace

auto open_writer(std::filesystem::path const& path, std::string_view identity, migration_mode mode)
    -> std::expected<database, error> {
  auto const mode_name = mode == migration_mode::apply ? std::string_view{"apply"} : std::string_view{"require"};
  auto       opened    = open_writer_unlogged(path, identity, mode);
  if (!opened) {
    store_log.error("store failed to open", {{"mode", mode_name}, {"code", code_name(opened.error().code())}});
  } else {
    store_log.info("store opened", {{"mode", mode_name}});
  }
  return opened;
}

auto recorded(std::filesystem::path const& path, std::string_view version) -> bool {
  auto failure = std::error_code{};
  if (!std::filesystem::exists(path, failure)) {
    return false;
  }
  auto opened = open_connection(sqlite::options{.path_ = path, .create_ = false});
  if (!opened) {
    return false;
  }
  auto* statement = static_cast<sqlite3_stmt*>(nullptr);
  // A store without the table has none.
  auto const found =
      sqlite3_prepare_v2(opened->native_handle(),
                         "select 1 from version_uses where version = ?1 and id = (select max(id) from version_uses)", -1,
                         &statement, nullptr) == SQLITE_OK &&
      sqlite3_bind_text(statement, 1, version.data(), static_cast<int>(version.size()), nullptr) == SQLITE_OK &&
      sqlite3_step(statement) == SQLITE_ROW;
  sqlite3_finalize(statement);
  return found;
}

auto record_use(std::filesystem::path const& path, std::string_view identity, std::string_view version)
    -> std::expected<void, error> {
  // Read first, so that a command that changes nothing takes no write lock.
  if (recorded(path, version)) {
    return {};
  }
  // Two statements, each whole by itself: the row of a version that another one followed moves to the end, and a new
  // version gets one.
  auto const write = [version](sqlite3* open) {
    constexpr auto statements = std::array<std::string_view, 2>{
        "update version_uses set id = (select max(id) from version_uses) + 1, used_at = current_timestamp "
        "where version = ?1 and id < (select max(id) from version_uses)",
        "insert into version_uses (version) select ?1 where not exists (select 1 from version_uses where version = ?1)"};
    auto done = execute(open, statements[0], {version}, "record the version that uses the database");
    return done ? execute(open, statements[1], {version}, "record the version that uses the database") : done;
  };
  // A store that has the table is told before it is migrated: a process that dies in the middle of a migration must not
  // leave the store naming only the versions before it. A store that another database's or a newer Centurion's writer
  // made is left to `open_writer` to refuse, with nothing written.
  auto failure = std::error_code{};
  if (std::filesystem::exists(path, failure)) {
    auto early = open_connection(sqlite::options{.path_ = path, .create_ = false});
    if (early && read_versions(*early)) {
      auto const stored = stored_identity(early->native_handle());
      auto const absent = table_missing(early->native_handle(), "version_uses");
      // Said without an attempt to open it for writing, which would log an error in a command that goes on.
      if (stored && !stored->empty() && *stored != identity) {
        return std::unexpected(error(error_code::store_mismatch, mismatch(*stored, identity)));
      }
      if (stored && (stored->empty() || *stored == identity) && absent && !*absent) {
        if (auto done = write(early->native_handle()); !done) {
          return std::unexpected(storage(done.error()));
        }
      }
    }
  }
  auto writer = open_writer(path, identity);
  if (!writer) {
    return std::unexpected(std::move(writer.error()));
  }
  if (auto done = write(writer->native_handle()); !done) {
    return std::unexpected(storage(done.error()));
  }
  return {};
}

auto refuses_writer(std::filesystem::path const& path, std::string_view identity) -> std::expected<void, error> {
  auto       failure = std::error_code{};
  auto const exists  = std::filesystem::exists(path, failure);
  if (failure) {
    return std::unexpected(
        error(error_code::store_unavailable, std::format("cannot look for the store {}: {}", path.string(), failure.message())));
  }
  if (!exists) {
    return {};
  }
  auto opened = open_connection(sqlite::options{.path_ = path, .create_ = false, .read_only_ = true});
  if (!opened) {
    return std::unexpected(error(error_code::store_unavailable, std::string{opened.error().message()}));
  }
  auto const stored = stored_identity(opened->native_handle());
  if (!stored) {
    return std::unexpected(stored.error());
  }
  if (!stored->empty() && *stored != identity) {
    return std::unexpected(error(error_code::store_mismatch, mismatch(*stored, identity)));
  }
  if (auto versions = read_versions(*opened); !versions) {
    return std::unexpected(std::move(versions.error()));
  }
  return {};
}

auto open_reader(std::filesystem::path const& path, std::string_view identity) -> std::expected<std::optional<reader>, error> {
  auto       failure = std::error_code{};
  auto const exists  = std::filesystem::exists(path, failure);
  if (failure) {
    return std::unexpected(
        error(error_code::store_unavailable, std::format("cannot look for the store {}: {}", path.string(), failure.message())));
  }
  if (!exists) {
    return std::optional<reader>{};
  }
  // Opened read only, so that no reader writes the store whatever it goes on to ask.
  auto opened = open_connection(sqlite::options{.path_ = path, .create_ = false, .read_only_ = true});
  if (!opened) {
    return std::unexpected(error(error_code::store_unavailable, std::string{opened.error().message()}));
  }
  // The versions are read for one purpose: a store with a migration this binary does not know is not read.
  if (auto versions = read_versions(*opened); !versions) {
    return std::unexpected(std::move(versions.error()));
  }
  auto found  = reader{.connection_ = std::move(*opened), .warning_ = {}};
  auto stored = stored_identity(found.connection_.native_handle());
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (!stored->empty() && *stored != identity) {
    found.warning_ = mismatch(*stored, identity);
  }
  return std::optional<reader>{std::move(found)};
}

// ---------------------------------------------------------------------------
// The plan record

auto validate(plan const& value) -> std::expected<void, error> {
  if (auto problem = text_problem(value.summary_, 2000, true)) {
    return invalid(std::format("summary {}", *problem));
  }
  if (value.steps_.empty() || value.steps_.size() > max_steps) {
    return invalid(std::format("steps must be 1 to {} steps", max_steps));
  }
  std::set<std::string_view> seen;
  for (auto const& [index, step] : std::views::enumerate(value.steps_)) {
    auto const where = std::format("steps[{}]", index + 1);
    if (auto problem = id_problem(step.id_)) {
      return invalid(std::format("{} id {}", where, *problem));
    }
    if (!seen.insert(step.id_).second) {
      return invalid(std::format("{} repeats the id {}", where, step.id_));
    }
    if (auto problem = text_problem(step.title_, 120, false)) {
      return invalid(std::format("{} title {}", where, *problem));
    }
    if (auto problem = text_problem(step.commit_message_, 100, false)) {
      return invalid(std::format("{} commit {}", where, *problem));
    }
    if (auto problem = text_problem(step.instructions_, 4000, true)) {
      return invalid(std::format("{} instructions {}", where, *problem));
    }
    if (step.paths_.size() > max_paths) {
      return invalid(std::format("{} paths must be at most {} paths", where, max_paths));
    }
    for (auto const& path : step.paths_) {
      if (auto problem = text_problem(path, 256, false)) {
        return invalid(std::format("{} path {}", where, *problem));
      }
    }
    if (step.checks_.size() > max_checks) {
      return invalid(std::format("{} checks must be at most {} checks", where, max_checks));
    }
    for (auto const& check : step.checks_) {
      if (auto problem = text_problem(check.name_, 64, false)) {
        return invalid(std::format("{} check name {}", where, *problem));
      }
      if (check.argv_.empty() || check.argv_.size() > max_argv) {
        return invalid(std::format("{} check argv must be 1 to {} words", where, max_argv));
      }
      for (auto const& word : check.argv_) {
        if (auto problem = text_problem(word, 1024, true)) {
          return invalid(std::format("{} check argv {}", where, *problem));
        }
      }
    }
  }
  if (canonical(value).size() > max_plan_bytes) {
    return invalid(std::format("the plan is more than {} bytes", max_plan_bytes));
  }
  return {};
}

auto canonical(plan const& value) -> std::string {
  json::writer out;
  out.begin_object().key("summary").value(std::string_view{value.summary_}).key("steps").begin_array();
  for (auto const& step : value.steps_) {
    out.begin_object()
        .key("id")
        .value(std::string_view{step.id_})
        .key("title")
        .value(std::string_view{step.title_})
        .key("commit")
        .value(std::string_view{step.commit_message_})
        .key("instructions")
        .value(std::string_view{step.instructions_})
        .key("paths");
    write_paths(out, step);
    out.key("checks");
    write_checks(out, step);
    out.end_object();
  }
  out.end_array().end_object();
  return text_of(out);
}

auto digest(plan const& value) -> std::string {
  return engine::crypto::sha256_hex(canonical(value));
}

auto put_plan(database& target, std::string_view run_id, std::string_view writer_run_id, std::int64_t revision, plan const& value)
    -> std::expected<put_result, error> {
  if (auto problem = run_identifier_problem(run_id)) {
    return invalid(std::format("run id {}", *problem));
  }
  if (auto problem = run_identifier_problem(writer_run_id)) {
    return invalid(std::format("writer run id {}", *problem));
  }
  if (revision < 1) {
    return invalid("revision must be 1 or more");
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto sha256 = digest(value);

  auto* const connection = target.native_handle();
  if (connection == nullptr) {
    return std::unexpected(error(error_code::store_unavailable, "the store is closed"));
  }
  sqlite::writer_transaction transaction{connection};
  if (auto begun = transaction.begin("record a plan"); !begun) {
    return std::unexpected(storage(begun.error()));
  }

  {
    sqlite::statement statement;
    auto const        arguments = std::array<argument, 2>{run_id, revision};
    if (auto prepared = prepare(connection, statement, "select plan_sha256 from plans where run_id = ?1 and revision = ?2",
                                arguments, "look for the plan revision");
        !prepared) {
      return std::unexpected(storage(prepared.error()));
    }
    auto const code = sqlite3_step(statement.get());
    if (code == SQLITE_ROW) {
      auto stored = column_text(statement.get(), 0);
      if (stored == sha256) {
        return put_result{.sha256_ = std::move(sha256), .created_ = false};
      }
      return std::unexpected(
          error(error_code::record_conflict,
                std::format("plan revision {} of run {} is already recorded with different content", revision, run_id)));
    }
    if (code != SQLITE_DONE) {
      return std::unexpected(storage(sqlite::sqlite_error(connection, "look for the plan revision")));
    }
  }

  auto const now =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  if (auto inserted =
          execute(connection,
                  "insert into plans (run_id, revision, writer_run_id, summary, step_count, plan_sha256, recorded_at_ms) "
                  "values (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
                  {run_id, revision, writer_run_id, std::string_view{value.summary_},
                   static_cast<std::int64_t>(value.steps_.size()), std::string_view{sha256}, static_cast<std::int64_t>(now)},
                  "record a plan");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  for (auto const& [index, step] : std::views::enumerate(value.steps_)) {
    auto const paths  = paths_text(step);
    auto const checks = checks_text(step);
    if (auto inserted = execute(connection,
                                "insert into plan_steps (run_id, revision, position, step_id, title, commit_message, paths_json, "
                                "checks_json, instructions) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)",
                                {run_id, revision, static_cast<std::int64_t>(index + 1), std::string_view{step.id_},
                                 std::string_view{step.title_}, std::string_view{step.commit_message_}, std::string_view{paths},
                                 std::string_view{checks}, std::string_view{step.instructions_}},
                                "record a plan step");
        !inserted) {
      return std::unexpected(storage(inserted.error()));
    }
  }
  if (auto committed = transaction.commit("record a plan"); !committed) {
    return std::unexpected(storage(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto get_plan(database& source, std::string_view run_id, std::optional<std::int64_t> revision)
    -> std::expected<std::optional<stored_plan>, error> {
  auto* const connection = source.native_handle();
  if (connection == nullptr) {
    return std::unexpected(error(error_code::store_unavailable, "the store is closed"));
  }
  // A store that no writer has migrated has no table: nothing is recorded.
  if (auto const absent = table_missing(connection, "plans"); !absent) {
    return std::unexpected(absent.error());
  } else if (*absent) {
    return std::optional<stored_plan>{};
  }
  stored_plan found;
  {
    sqlite::statement statement;
    auto const        latest    = std::array<argument, 1>{run_id};
    auto const        exact     = std::array<argument, 2>{run_id, revision.value_or(0)};
    auto const        arguments = revision ? std::span<argument const>{exact} : std::span<argument const>{latest};
    auto const*       sql = revision ? "select run_id, revision, writer_run_id, plan_sha256, recorded_at_ms, summary from plans "
                                       "where run_id = ?1 and revision = ?2"
                                     : "select run_id, revision, writer_run_id, plan_sha256, recorded_at_ms, summary from plans "
                                       "where run_id = ?1 order by revision desc limit 1";
    if (auto prepared = prepare(connection, statement, sql, arguments, "read a plan"); !prepared) {
      return std::unexpected(storage(prepared.error()));
    }
    auto const code = sqlite3_step(statement.get());
    if (code == SQLITE_DONE) {
      return std::optional<stored_plan>{};
    }
    if (code != SQLITE_ROW) {
      return std::unexpected(storage(sqlite::sqlite_error(connection, "read a plan")));
    }
    found.run_id_           = column_text(statement.get(), 0);
    found.revision_         = sqlite3_column_int64(statement.get(), 1);
    found.writer_run_id_    = column_text(statement.get(), 2);
    found.sha256_           = column_text(statement.get(), 3);
    found.recorded_at_ms_   = sqlite3_column_int64(statement.get(), 4);
    found.content_.summary_ = column_text(statement.get(), 5);
  }
  {
    sqlite::statement statement;
    auto const        arguments = std::array<argument, 2>{std::string_view{found.run_id_}, found.revision_};
    if (auto prepared = prepare(connection, statement,
                                "select step_id, title, commit_message, paths_json, checks_json, instructions from plan_steps "
                                "where run_id = ?1 and revision = ?2 order by position",
                                arguments, "read the plan's steps");
        !prepared) {
      return std::unexpected(storage(prepared.error()));
    }
    for (auto code = sqlite3_step(statement.get()); code != SQLITE_DONE; code = sqlite3_step(statement.get())) {
      if (code != SQLITE_ROW) {
        return std::unexpected(storage(sqlite::sqlite_error(connection, "read the plan's steps")));
      }
      plan_step step;
      step.id_             = column_text(statement.get(), 0);
      step.title_          = column_text(statement.get(), 1);
      step.commit_message_ = column_text(statement.get(), 2);
      step.instructions_   = column_text(statement.get(), 5);
      auto paths           = read_paths(column_text(statement.get(), 3));
      if (!paths) {
        return std::unexpected(std::move(paths.error()));
      }
      auto checks = read_checks(column_text(statement.get(), 4));
      if (!checks) {
        return std::unexpected(std::move(checks.error()));
      }
      step.paths_  = std::move(*paths);
      step.checks_ = std::move(*checks);
      found.content_.steps_.push_back(std::move(step));
    }
  }
  return std::optional<stored_plan>{std::move(found)};
}

// ---------------------------------------------------------------------------
// The gate and steering records

namespace {

auto validate_gate_up_to(gate const& value, std::size_t most_summary_bytes) -> std::expected<void, error> {
  if (auto problem = name_problem(value.name_)) {
    return invalid(std::format("name {}", *problem));
  }
  if (auto problem = text_problem(value.summary_, most_summary_bytes, true)) {
    return invalid(std::format("summary {}", *problem));
  }
  if (value.answers_.empty() || value.answers_.size() > max_gate_answers) {
    return invalid(std::format("answers must be 1 to {} decisions", max_gate_answers));
  }
  std::set<std::string_view> seen;
  for (auto const& answer : value.answers_) {
    if (auto problem = id_problem(answer)) {
      return invalid(std::format("answers {}", *problem));
    }
    if (!seen.insert(answer).second) {
      return invalid(std::format("answers repeat {}", answer));
    }
  }
  return {};
}

} // namespace

auto validate(gate const& value) -> std::expected<void, error> {
  return validate_gate_up_to(value, max_gate_summary_bytes);
}

auto validate(gate_settlement const& value) -> std::expected<void, error> {
  if (auto problem = id_problem(value.decision_)) {
    return invalid(std::format("decision {}", *problem));
  }
  if (value.answer_id_) {
    if (auto problem = token_problem(*value.answer_id_, max_identifier_bytes)) {
      return invalid(std::format("answer id {}", *problem));
    }
  }
  return {};
}

auto validate_gate_key(std::string_view key) -> std::expected<void, error> {
  if (auto problem = gate_key_problem(key)) {
    return invalid(std::format("gate key {}", *problem));
  }
  return {};
}

auto canonical(gate const& value) -> std::string {
  json::writer out;
  out.begin_object().key("name").value(std::string_view{value.name_}).key("summary").value(std::string_view{value.summary_});
  out.key("answers").begin_array();
  for (auto const& answer : value.answers_) {
    out.value(std::string_view{answer});
  }
  out.end_array().end_object();
  return text_of(out);
}

auto digest(gate const& value) -> std::string {
  return digest_of(canonical(value));
}

auto kind_of(gate const& value) -> gate_kind {
  auto const decides = [](std::string const& each) { return each == "approve" || each == "reject" || each == "revise"; };
  return !value.answers_.empty() && value.answers_.front() == question_marker && std::ranges::none_of(value.answers_, decides)
             ? gate_kind::question
             : gate_kind::approval;
}

auto canonical(gate_answer const& value) -> std::string {
  json::writer out;
  out.begin_object()
      .key("answer_id")
      .value(std::string_view{value.answer_id_})
      .key("interaction_id")
      .value(std::string_view{value.interaction_id_})
      .key("decision")
      .value(std::string_view{value.decision_})
      .key("reason")
      .value(std::string_view{value.reason_})
      .key("by")
      .value(std::string_view{value.by_principal_})
      .end_object();
  return text_of(out);
}

auto digest(gate_answer const& value) -> std::string {
  return digest_of(canonical(value));
}

auto canonical(gate_settlement const& value) -> std::string {
  json::writer out;
  out.begin_object().key("answer_id");
  if (value.answer_id_) {
    out.value(std::string_view{*value.answer_id_});
  } else {
    out.null();
  }
  out.key("decision").value(std::string_view{value.decision_}).end_object();
  return text_of(out);
}

auto digest(gate_settlement const& value) -> std::string {
  return digest_of(canonical(value));
}

auto canonical(steering_note const& value) -> std::string {
  json::writer out;
  out.begin_object()
      .key("target")
      .value(std::string_view{value.target_run_id_})
      .key("by")
      .value(std::string_view{value.by_principal_})
      .key("key")
      .value(std::string_view{value.request_key_})
      .key("note")
      .value(std::string_view{value.note_})
      .end_object();
  return text_of(out);
}

auto digest(steering_note const& value) -> std::string {
  return digest_of(canonical(value));
}

namespace {

auto gate_where(std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key) -> std::string {
  return std::format("gate {} of run {} (opened by {})", gate_key, run_id, gate_run_id);
}

constexpr auto gate_columns =
    std::string_view{"run_id, gate_run_id, gate_key, name, summary, answers_json, opened_at_ms, sha256"};

auto stored_gate_of(sqlite3_stmt* row) -> std::expected<stored_gate, error> {
  auto answers = answers_of(column_text(row, 5));
  if (!answers) {
    return std::unexpected(std::move(answers.error()));
  }
  return stored_gate{.run_id_       = column_text(row, 0),
                     .gate_run_id_  = column_text(row, 1),
                     .gate_key_     = column_text(row, 2),
                     .sha256_       = column_text(row, 7),
                     .opened_at_ms_ = sqlite3_column_int64(row, 6),
                     .content_ =
                         gate{.name_ = column_text(row, 3), .summary_ = column_text(row, 4), .answers_ = std::move(*answers)}};
}

constexpr auto answer_columns = std::string_view{
    "run_id, gate_run_id, gate_key, answer_id, interaction_id, decision, reason, by_principal, answered_at_ms, sha256"};

auto stored_answer_of(sqlite3_stmt* row) -> std::expected<stored_gate_answer, error> {
  return stored_gate_answer{.run_id_         = column_text(row, 0),
                            .gate_run_id_    = column_text(row, 1),
                            .gate_key_       = column_text(row, 2),
                            .sha256_         = column_text(row, 9),
                            .answered_at_ms_ = sqlite3_column_int64(row, 8),
                            .content_        = gate_answer{.answer_id_      = column_text(row, 3),
                                                           .interaction_id_ = column_text(row, 4),
                                                           .decision_       = column_text(row, 5),
                                                           .reason_         = column_text(row, 6),
                                                           .by_principal_   = column_text(row, 7)}};
}

constexpr auto settlement_columns = std::string_view{"run_id, gate_run_id, gate_key, answer_id, decision, settled_at_ms, sha256"};

auto stored_settlement_of(sqlite3_stmt* row) -> std::expected<stored_gate_settlement, error> {
  auto settlement = gate_settlement{.answer_id_ = std::nullopt, .decision_ = column_text(row, 4)};
  if (sqlite3_column_type(row, 3) != SQLITE_NULL) {
    settlement.answer_id_ = column_text(row, 3);
  }
  return stored_gate_settlement{.run_id_        = column_text(row, 0),
                                .gate_run_id_   = column_text(row, 1),
                                .gate_key_      = column_text(row, 2),
                                .sha256_        = column_text(row, 6),
                                .settled_at_ms_ = sqlite3_column_int64(row, 5),
                                .content_       = std::move(settlement)};
}

constexpr auto note_columns =
    std::string_view{"run_id, note_id, target_run_id, request_key, by_principal, note, sent_at_ms, sha256"};

auto stored_note_of(sqlite3_stmt* row) -> std::expected<stored_steering_note, error> {
  return stored_steering_note{.run_id_     = column_text(row, 0),
                              .sha256_     = column_text(row, 7),
                              .sent_at_ms_ = sqlite3_column_int64(row, 6),
                              .content_    = steering_note{.note_id_       = column_text(row, 1),
                                                           .target_run_id_ = column_text(row, 2),
                                                           .by_principal_  = column_text(row, 4),
                                                           .request_key_   = column_text(row, 3),
                                                           .note_          = column_text(row, 5)}};
}

auto begin_write(sqlite::writer_transaction& transaction, std::string_view context) -> std::expected<void, error> {
  if (auto begun = transaction.begin(context); !begun) {
    return std::unexpected(storage(begun.error()));
  }
  return {};
}

auto commit_write(sqlite::writer_transaction& transaction, std::string_view context) -> std::expected<void, error> {
  if (auto committed = transaction.commit(context); !committed) {
    return std::unexpected(storage(committed.error()));
  }
  return {};
}

/// Whether a gate is recorded.
auto gate_recorded(sqlite3* connection, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key)
    -> std::expected<bool, error> {
  auto found = find_digest(connection, "select sha256 from gates where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3",
                           {run_id, gate_run_id, gate_key}, "look for the gate");
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  return found->has_value();
}

} // namespace

auto put_gate(database& target, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
              gate const& value) -> std::expected<put_result, error> {
  if (auto checked = check_gate_identity(run_id, gate_run_id, gate_key); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a gate"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = find_digest(*connection, "select sha256 from gates where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3",
                            {run_id, gate_run_id, gate_key}, "look for the gate");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    // A gate that shows a publication is not the same gate when it is recorded again without one.
    auto shown = query_rows_in<int>(*connection, "gate_publications",
                                    "select 1 from gate_publications where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3",
                                    {run_id, gate_run_id, gate_key}, "look for the gate's publication",
                                    [](sqlite3_stmt*) -> std::expected<int, error> { return 1; });
    if (!shown) {
      return std::unexpected(std::move(shown.error()));
    }
    if (**stored == sha256 && shown->empty()) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict("the gate", gate_where(run_id, gate_run_id, gate_key));
  }
  auto const answers = string_list_text(value.answers_);
  if (auto inserted = execute(*connection,
                              "insert into gates (run_id, gate_run_id, gate_key, name, summary, answers_json, opened_at_ms, "
                              "sha256) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)",
                              {run_id, gate_run_id, gate_key, std::string_view{value.name_}, std::string_view{value.summary_},
                               std::string_view{answers}, now_ms(), std::string_view{sha256}},
                              "record a gate");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record a gate"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

namespace {

/// Writes the action record of a row in the caller's transaction, in state @p state (`pending` for an operation that will act
/// on a run, `recorded` for a row that reaches none); a record already there must name the same actor and action.
auto record_action(sqlite3* connection, std::string_view run_id, std::string_view record, std::string_view record_key,
                   action_attempt const& acted, std::string_view state = "pending") -> std::expected<void, error> {
  if (auto problem = token_problem(acted.actor_id_, max_identifier_bytes)) {
    return invalid(std::format("actor id {}", *problem));
  }
  if (acted.action_ != "revise_loop" && (!valid_action(acted.action_) || acted.action_ == "manage")) {
    return invalid(std::format("action {:?} is not one a record names", std::string_view{acted.action_}.substr(0, 64)));
  }
  if (acted.request_key_) {
    if (auto problem = token_problem(*acted.request_key_, max_identifier_bytes)) {
      return invalid(std::format("request key {}", *problem));
    }
  }
  struct found {
    std::string actor_id_;
    std::string action_;
  };
  auto existing = query_rows<found>(
      connection, "select actor_id, action from action_records where run_id = ?1 and record = ?2 and record_key = ?3",
      {run_id, record, record_key}, "look for the action record",
      [](sqlite3_stmt* row) -> std::expected<found, error> { return found{column_text(row, 0), column_text(row, 1)}; });
  if (!existing) {
    return std::unexpected(std::move(existing.error()));
  }
  if (!existing->empty()) {
    if (existing->front().actor_id_ == acted.actor_id_ && existing->front().action_ == acted.action_) {
      return {};
    }
    return conflict(std::format("the action record of {} {}", record, record_key), std::format("run {}", run_id));
  }
  if (auto inserted =
          execute(connection,
                  "insert into action_records (run_id, record, record_key, actor_id, action, principal, request_key, "
                  "state, error, acted_at_ms, source) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, null, ?9, ?10)",
                  {run_id, record, record_key, std::string_view{acted.actor_id_}, std::string_view{acted.action_},
                   nullable(acted.principal_), nullable(acted.request_key_), state, now_ms(), nullable(acted.source_)},
                  "record who acted");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  return {};
}

/// Checks an answer attempt and the gate it names, before any transaction.
auto gate_answer_problem(std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                         gate_answer const& value) -> std::expected<void, error> {
  if (auto checked = check_gate_identity(run_id, gate_run_id, gate_key); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto problem = token_problem(value.answer_id_, max_identifier_bytes)) {
    return invalid(std::format("answer id {}", *problem));
  }
  if (auto problem = token_problem(value.interaction_id_, max_identifier_bytes)) {
    return invalid(std::format("interaction id {}", *problem));
  }
  if (auto problem = id_problem(value.decision_)) {
    return invalid(std::format("decision {}", *problem));
  }
  if (!value.reason_.empty()) {
    if (auto problem = text_problem(value.reason_, max_reason_bytes, true)) {
      return invalid(std::format("reason {}", *problem));
    }
  }
  if (auto problem = token_problem(value.by_principal_, max_identifier_bytes)) {
    return invalid(std::format("principal {}", *problem));
  }
  return {};
}

/// Writes an answer attempt in the caller's transaction: the gate must accept its decision, and an attempt already stored
/// under its identifier must have the same digest (`record_conflict` otherwise).
/// @return Whether a row was written.
auto insert_gate_answer(sqlite3* connection, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                        gate_answer const& value, std::string_view sha256) -> std::expected<bool, error> {
  auto accepted = query_rows<std::vector<std::string>>(
      connection, "select answers_json from gates where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3",
      {run_id, gate_run_id, gate_key}, "look for the gate", [](sqlite3_stmt* row) { return answers_of(column_text(row, 0)); });
  if (!accepted) {
    return std::unexpected(std::move(accepted.error()));
  }
  if (accepted->empty()) {
    return invalid(std::format("{} is not recorded", gate_where(run_id, gate_run_id, gate_key)));
  }
  if (!std::ranges::contains(accepted->front(), value.decision_)) {
    return invalid(std::format("decision {} is not one the gate accepts", value.decision_));
  }
  auto stored = find_digest(connection,
                            "select sha256 from gate_answers where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3 and "
                            "answer_id = ?4",
                            {run_id, gate_run_id, gate_key, std::string_view{value.answer_id_}}, "look for the answer");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (**stored != sha256) {
      return conflict(std::format("answer {}", value.answer_id_), gate_where(run_id, gate_run_id, gate_key));
    }
    return false;
  }
  if (auto inserted = execute(connection,
                              "insert into gate_answers (run_id, gate_run_id, gate_key, answer_id, interaction_id, decision, "
                              "reason, by_principal, answered_at_ms, sha256) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
                              {run_id, gate_run_id, gate_key, std::string_view{value.answer_id_},
                               std::string_view{value.interaction_id_}, std::string_view{value.decision_},
                               std::string_view{value.reason_}, std::string_view{value.by_principal_}, now_ms(), sha256},
                              "record a gate answer");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  return true;
}

auto write_gate_answer(database& target, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                       gate_answer const& value, action_attempt const* acted) -> std::expected<put_result, error> {
  if (auto checked = gate_answer_problem(run_id, gate_run_id, gate_key, value); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a gate answer"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto created = insert_gate_answer(*connection, run_id, gate_run_id, gate_key, value, sha256);
  if (!created) {
    return std::unexpected(std::move(created.error()));
  }
  if (!*created && acted == nullptr) {
    return put_result{.sha256_ = std::move(sha256), .created_ = false};
  }
  if (acted != nullptr) {
    auto const record_key = gate_answer_record_key(gate_run_id, gate_key, value.answer_id_);
    if (auto recorded = record_action(*connection, run_id, "gate_answer", record_key, *acted); !recorded) {
      return std::unexpected(std::move(recorded.error()));
    }
  }
  if (auto committed = commit_write(transaction, "record a gate answer"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = *created};
}

} // namespace

auto put_gate_answer(database& target, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                     gate_answer const& value) -> std::expected<put_result, error> {
  return write_gate_answer(target, run_id, gate_run_id, gate_key, value, nullptr);
}

auto put_gate_answer(database& target, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                     gate_answer const& value, action_attempt const& acted) -> std::expected<put_result, error> {
  return write_gate_answer(target, run_id, gate_run_id, gate_key, value, &acted);
}

auto put_gate_settlement(database& target, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                         gate_settlement const& value) -> std::expected<put_result, error> {
  if (auto checked = check_gate_identity(run_id, gate_run_id, gate_key); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a gate settlement"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto recorded = gate_recorded(*connection, run_id, gate_run_id, gate_key);
  if (!recorded) {
    return std::unexpected(std::move(recorded.error()));
  }
  if (!*recorded) {
    return invalid(std::format("{} is not recorded", gate_where(run_id, gate_run_id, gate_key)));
  }
  auto stored =
      find_digest(*connection, "select sha256 from gate_settlements where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3",
                  {run_id, gate_run_id, gate_key}, "look for the settlement");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (**stored == sha256) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict("the settlement", gate_where(run_id, gate_run_id, gate_key));
  }
  // The answer identifier may be null, which an argument list cannot say, so it is bound after the others.
  sqlite::statement insert;
  if (auto prepared = prepare(*connection, insert,
                              "insert into gate_settlements (run_id, gate_run_id, gate_key, decision, settled_at_ms, sha256, "
                              "answer_id) values (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
                              std::array<argument, 6>{run_id, gate_run_id, gate_key, std::string_view{value.decision_}, now_ms(),
                                                      std::string_view{sha256}},
                              "record a gate settlement");
      !prepared) {
    return std::unexpected(storage(prepared.error()));
  }
  if (value.answer_id_) {
    if (auto bound = sqlite::bind_text(*connection, insert.get(), 7, *value.answer_id_, "record a gate settlement"); !bound) {
      return std::unexpected(storage(bound.error()));
    }
  } else if (sqlite3_bind_null(insert.get(), 7) != SQLITE_OK) {
    return std::unexpected(storage(sqlite::sqlite_error(*connection, "record a gate settlement")));
  }
  if (sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(storage(sqlite::constraint_error(*connection, "record a gate settlement")));
  }
  if (auto committed = commit_write(transaction, "record a gate settlement"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

namespace {

auto write_steering_note(database& target, std::string_view run_id, steering_note const& value, action_attempt const* acted)
    -> std::expected<note_result, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return invalid(std::format("run id {}", *problem));
  }
  if (auto problem = token_problem(value.note_id_, max_identifier_bytes)) {
    return invalid(std::format("note id {}", *problem));
  }
  if (auto problem = token_problem(value.target_run_id_, max_identifier_bytes)) {
    return invalid(std::format("target run id {}", *problem));
  }
  if (auto problem = token_problem(value.by_principal_, max_identifier_bytes)) {
    return invalid(std::format("principal {}", *problem));
  }
  if (auto problem = token_problem(value.request_key_, max_identifier_bytes)) {
    return invalid(std::format("request key {}", *problem));
  }
  if (auto problem = text_problem(value.note_, max_note_bytes, true)) {
    return invalid(std::format("note {}", *problem));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a steering note"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  struct found {
    std::string note_id_;
    std::string sha256_;
  };
  auto existing = query_rows<found>(
      *connection, "select note_id, sha256 from steering_notes where run_id = ?1 and by_principal = ?2 and request_key = ?3",
      {run_id, std::string_view{value.by_principal_}, std::string_view{value.request_key_}}, "look for the note",
      [](sqlite3_stmt* row) -> std::expected<found, error> { return found{column_text(row, 0), column_text(row, 1)}; });
  if (!existing) {
    return std::unexpected(std::move(existing.error()));
  }
  if (!existing->empty()) {
    auto& row = existing->front();
    if (row.sha256_ != sha256) {
      return conflict(std::format("request {}", value.request_key_), std::format("run {}", run_id));
    }
    if (acted != nullptr) {
      if (auto recorded = record_action(*connection, run_id, "steering_note", row.note_id_, *acted); !recorded) {
        return std::unexpected(std::move(recorded.error()));
      }
      if (auto committed = commit_write(transaction, "record a steering note"); !committed) {
        return std::unexpected(std::move(committed.error()));
      }
    }
    return note_result{.note_id_ = std::move(row.note_id_), .sha256_ = std::move(sha256), .created_ = false};
  }
  if (auto inserted = execute(*connection,
                              "insert into steering_notes (run_id, note_id, target_run_id, request_key, by_principal, note, "
                              "sent_at_ms, sha256) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)",
                              {run_id, std::string_view{value.note_id_}, std::string_view{value.target_run_id_},
                               std::string_view{value.request_key_}, std::string_view{value.by_principal_},
                               std::string_view{value.note_}, now_ms(), std::string_view{sha256}},
                              "record a steering note");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (acted != nullptr) {
    if (auto recorded = record_action(*connection, run_id, "steering_note", value.note_id_, *acted); !recorded) {
      return std::unexpected(std::move(recorded.error()));
    }
  }
  if (auto committed = commit_write(transaction, "record a steering note"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return note_result{.note_id_ = value.note_id_, .sha256_ = std::move(sha256), .created_ = true};
}

} // namespace

auto put_steering_note(database& target, std::string_view run_id, steering_note const& value)
    -> std::expected<note_result, error> {
  return write_steering_note(target, run_id, value, nullptr);
}

auto put_steering_note(database& target, std::string_view run_id, steering_note const& value, action_attempt const& acted)
    -> std::expected<note_result, error> {
  return write_steering_note(target, run_id, value, &acted);
}

auto get_gate(database& source, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key)
    -> std::expected<std::optional<stored_gate>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<stored_gate>(
      *connection, "gates",
      std::format("select {} from gates where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3", gate_columns),
      {run_id, gate_run_id, gate_key}, "read a gate", stored_gate_of));
}

auto list_gates(database& source, std::string_view run_id) -> std::expected<std::vector<stored_gate>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return query_rows_in<stored_gate>(
      *connection, "gates",
      std::format("select {} from gates where run_id = ?1 order by opened_at_ms, gate_run_id, gate_key", gate_columns), {run_id},
      "list gates", stored_gate_of);
}

auto get_gate_answer(database& source, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                     std::string_view answer_id) -> std::expected<std::optional<stored_gate_answer>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<stored_gate_answer>(
      *connection, "gate_answers",
      std::format("select {} from gate_answers where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3 and answer_id = ?4",
                  answer_columns),
      {run_id, gate_run_id, gate_key, answer_id}, "read a gate answer", stored_answer_of));
}

auto get_answer_origin(database& source, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                       std::string_view answer_id) -> std::expected<std::optional<answer_origin>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto const absent = table_missing(*connection, "action_records");
  if (!absent) {
    return std::unexpected(absent.error());
  }
  if (*absent) {
    return std::optional<answer_origin>{};
  }
  // A store from before migration 0020 names no source and no delegation (a reader never migrates).
  auto const kept = has_column(*connection, "action_records", "source");
  if (!kept) {
    return std::unexpected(kept.error());
  }
  auto const record_key = gate_answer_record_key(gate_run_id, gate_key, answer_id);
  auto const sql        = std::format(
      "select a.kind, a.name, {} from action_records as r join actors as a on a.actor_id = r.actor_id where r.run_id = ?1 "
      "and r.record = 'gate_answer' and r.record_key = ?2",
      *kept ? "a.acts_for is not null, r.source" : "0, null");
  return first_of(query_rows<answer_origin>(*connection, sql, {run_id, std::string_view{record_key}}, "read who answered",
                                            [](sqlite3_stmt* row) -> std::expected<answer_origin, error> {
                                              return answer_origin{.actor_kind_ = column_text(row, 0),
                                                                   .actor_name_ = column_text(row, 1),
                                                                   .delegated_  = sqlite3_column_int(row, 2) != 0,
                                                                   .source_     = column_text(row, 3)};
                                            }));
}

auto list_gate_answers(database& source, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key)
    -> std::expected<std::vector<stored_gate_answer>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return query_rows_in<stored_gate_answer>(
      *connection, "gate_answers",
      std::format("select {} from gate_answers where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3 order by "
                  "answered_at_ms, answer_id",
                  answer_columns),
      {run_id, gate_run_id, gate_key}, "list gate answers", stored_answer_of);
}

auto get_gate_settlement(database& source, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key)
    -> std::expected<std::optional<stored_gate_settlement>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<stored_gate_settlement>(
      *connection, "gate_settlements",
      std::format("select {} from gate_settlements where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3", settlement_columns),
      {run_id, gate_run_id, gate_key}, "read a gate settlement", stored_settlement_of));
}

auto list_gate_settlements(database& source, std::string_view run_id)
    -> std::expected<std::vector<stored_gate_settlement>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return query_rows_in<stored_gate_settlement>(
      *connection, "gate_settlements",
      std::format("select {} from gate_settlements where run_id = ?1 order by settled_at_ms, gate_run_id, gate_key",
                  settlement_columns),
      {run_id}, "list gate settlements", stored_settlement_of);
}

auto get_steering_note(database& source, std::string_view run_id, std::string_view note_id)
    -> std::expected<std::optional<stored_steering_note>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<stored_steering_note>(
      *connection, "steering_notes",
      std::format("select {} from steering_notes where run_id = ?1 and note_id = ?2", note_columns), {run_id, note_id},
      "read a steering note", stored_note_of));
}

auto list_steering_notes(database& source, std::string_view run_id) -> std::expected<std::vector<stored_steering_note>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return query_rows_in<stored_steering_note>(
      *connection, "steering_notes",
      std::format("select {} from steering_notes where run_id = ?1 order by sent_at_ms, note_id", note_columns), {run_id},
      "list steering notes", stored_note_of);
}

// ---------------------------------------------------------------------------
// The workspace snapshot record

namespace {

auto lower_hex_commit(std::string_view text) -> bool {
  return text.size() == 40 && std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

auto write_files(json::writer& out, std::vector<snapshot_file> const& files) -> void {
  out.begin_array();
  for (auto const& file : files) {
    out.begin_object().key("path").value(std::string_view{file.path_});
    if (file.path_truncated_) {
      out.key("path_truncated").value(true);
    }
    auto const status = std::string{file.status_};
    out.key("status").value(std::string_view{status});
    if (file.uncommitted_) {
      out.key("uncommitted").value(true);
    }
    out.key("added").value(file.added_).key("removed").value(file.removed_);
    out.end_object();
  }
  out.end_array();
}

auto files_text(std::vector<snapshot_file> const& files) -> std::string {
  json::writer out;
  write_files(out, files);
  return text_of(out);
}

auto files_of(std::string_view text) -> std::expected<std::vector<snapshot_file>, error> {
  auto const corrupt  = [] { return error(error_code::storage, "a stored file list is not valid"); };
  auto       document = json::document::parse(text);
  if (!document) {
    return std::unexpected(corrupt());
  }
  auto const list = document->root().get_array();
  if (!list) {
    return std::unexpected(corrupt());
  }
  auto files = std::vector<snapshot_file>{};
  for (auto const item : *list) {
    auto path    = item.at_key("path").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto status  = item.at_key("status").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto added   = item.at_key("added").and_then([](json::value const& v) { return v.get<std::uint64_t>(); });
    auto removed = item.at_key("removed").and_then([](json::value const& v) { return v.get<std::uint64_t>(); });
    if (!path || !status || status->size() != 1 || !added || !removed) {
      return std::unexpected(corrupt());
    }
    files.push_back(snapshot_file{.path_           = std::move(*path),
                                  .status_         = status->front(),
                                  .added_          = *added,
                                  .removed_        = *removed,
                                  .path_truncated_ = item.at_key("path_truncated").has_value(),
                                  .uncommitted_    = item.at_key("uncommitted").has_value()});
  }
  return files;
}

constexpr auto snapshot_columns = std::string_view{
    "run_id, writer_run_id, call_key, label, base_commit, head, files_json, diff, truncated, sha256, recorded_at_ms"};

auto stored_snapshot_of(sqlite3_stmt* row) -> std::expected<stored_workspace_snapshot, error> {
  auto files = files_of(column_text(row, 6));
  if (!files) {
    return std::unexpected(std::move(files.error()));
  }
  return stored_workspace_snapshot{.run_id_         = column_text(row, 0),
                                   .writer_run_id_  = column_text(row, 1),
                                   .call_key_       = column_text(row, 2),
                                   .sha256_         = column_text(row, 9),
                                   .recorded_at_ms_ = sqlite3_column_int64(row, 10),
                                   .content_        = workspace_snapshot{.label_       = column_text(row, 3),
                                                                         .base_commit_ = column_text(row, 4),
                                                                         .head_        = column_text(row, 5),
                                                                         .files_       = std::move(*files),
                                                                         .diff_        = column_text(row, 7),
                                                                         .truncated_   = sqlite3_column_int64(row, 8) != 0}};
}

auto check_snapshot_identity(std::string_view run_id, std::string_view writer_run_id, std::string_view call_key)
    -> std::expected<void, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("run id {}", *problem)));
  }
  if (auto problem = token_problem(writer_run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("writer run id {}", *problem)));
  }
  if (auto problem = token_problem(call_key, max_snapshot_key_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("call key {}", *problem)));
  }
  return {};
}

} // namespace

auto validate(workspace_snapshot const& value) -> std::expected<void, error> {
  if (value.label_.size() > max_snapshot_label_bytes || !sqlite::valid_utf8(value.label_) ||
      std::ranges::any_of(value.label_,
                          [](char c) { return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f; })) {
    return invalid(std::format("label must be at most {} bytes of UTF-8 without control characters", max_snapshot_label_bytes));
  }
  if (!lower_hex_commit(value.base_commit_) || !lower_hex_commit(value.head_)) {
    return invalid("base commit and head must be 40 lowercase hex digits");
  }
  if (value.files_.size() > max_snapshot_files) {
    return invalid(std::format("a snapshot lists at most {} files", max_snapshot_files));
  }
  for (auto const& file : value.files_) {
    if (file.path_.empty() || file.path_.size() > max_snapshot_path_bytes || !sqlite::valid_utf8(file.path_)) {
      return invalid(std::format("a path must be 1 to {} bytes of UTF-8", max_snapshot_path_bytes));
    }
    if (std::string_view{"AMDT?"}.find(file.status_) == std::string_view::npos) {
      return invalid("a file status must be one of A, M, D, T and ?");
    }
  }
  if (files_text(value.files_).size() > max_snapshot_files_bytes) {
    return invalid(std::format("the file list must fit {} bytes", max_snapshot_files_bytes));
  }
  if (value.diff_.size() > max_snapshot_diff_bytes || !sqlite::valid_utf8(value.diff_)) {
    return invalid(std::format("the diff must be at most {} bytes of UTF-8", max_snapshot_diff_bytes));
  }
  return {};
}

auto canonical(workspace_snapshot const& value) -> std::string {
  json::writer out;
  out.begin_object()
      .key("label")
      .value(std::string_view{value.label_})
      .key("base_commit")
      .value(std::string_view{value.base_commit_})
      .key("head")
      .value(std::string_view{value.head_})
      .key("files");
  write_files(out, value.files_);
  out.key("diff").value(std::string_view{value.diff_}).key("truncated").value(value.truncated_).end_object();
  return text_of(out);
}

auto digest(workspace_snapshot const& value) -> std::string {
  return digest_of(canonical(value));
}

auto put_workspace_snapshot(database& target, std::string_view run_id, std::string_view writer_run_id, std::string_view call_key,
                            workspace_snapshot const& value) -> std::expected<snapshot_result, error> {
  if (auto checked = check_snapshot_identity(run_id, writer_run_id, call_key); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto const select = std::format("select {} from workspace_snapshots where run_id = ?1 and writer_run_id = ?2 and call_key = ?3",
                                  snapshot_columns);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a workspace snapshot"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto found = first_of(query_rows<stored_workspace_snapshot>(*connection, select, {run_id, writer_run_id, call_key},
                                                              "look for the snapshot", stored_snapshot_of));
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  if (*found) {
    // The first write wins: a repeat of the call gets what was recorded.
    return snapshot_result{.stored_ = std::move(**found), .created_ = false};
  }
  auto const sha256 = digest(value);
  auto const files  = files_text(value.files_);
  auto const at     = now_ms();
  if (auto inserted =
          execute(*connection,
                  "insert into workspace_snapshots (run_id, writer_run_id, call_key, label, base_commit, head, files_json, "
                  "diff, truncated, sha256, recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)",
                  {run_id, writer_run_id, call_key, std::string_view{value.label_}, std::string_view{value.base_commit_},
                   std::string_view{value.head_}, std::string_view{files}, std::string_view{value.diff_},
                   std::int64_t{value.truncated_ ? 1 : 0}, std::string_view{sha256}, at},
                  "record a workspace snapshot");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record a workspace snapshot"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return snapshot_result{.stored_  = stored_workspace_snapshot{.run_id_         = std::string{run_id},
                                                               .writer_run_id_  = std::string{writer_run_id},
                                                               .call_key_       = std::string{call_key},
                                                               .sha256_         = sha256,
                                                               .recorded_at_ms_ = at,
                                                               .content_        = value},
                         .created_ = true};
}

auto get_workspace_snapshot(database& source, std::string_view run_id, std::string_view writer_run_id, std::string_view call_key)
    -> std::expected<std::optional<stored_workspace_snapshot>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<stored_workspace_snapshot>(
      *connection, "workspace_snapshots",
      std::format("select {} from workspace_snapshots where run_id = ?1 and writer_run_id = ?2 and call_key = ?3",
                  snapshot_columns),
      {run_id, writer_run_id, call_key}, "read a workspace snapshot", stored_snapshot_of));
}

auto list_workspace_snapshots(database& source, std::string_view run_id, std::optional<std::string_view> writer_run_id)
    -> std::expected<std::vector<stored_workspace_snapshot>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  if (writer_run_id) {
    return query_rows_in<stored_workspace_snapshot>(
        *connection, "workspace_snapshots",
        std::format("select {} from workspace_snapshots where run_id = ?1 and writer_run_id = ?2 order by recorded_at_ms, "
                    "writer_run_id, call_key",
                    snapshot_columns),
        {run_id, *writer_run_id}, "list workspace snapshots", stored_snapshot_of);
  }
  return query_rows_in<stored_workspace_snapshot>(
      *connection, "workspace_snapshots",
      std::format("select {} from workspace_snapshots where run_id = ?1 order by recorded_at_ms, writer_run_id, call_key",
                  snapshot_columns),
      {run_id}, "list workspace snapshots", stored_snapshot_of);
}

// ---------------------------------------------------------------------------
// The Codex calls of a run tree

namespace {

auto check_codex_key(codex_call_key const& key) -> std::expected<void, error> {
  auto const fields = std::array<std::pair<std::string_view, std::string_view>, 4>{{{"run id", key.run_id_},
                                                                                    {"caller run id", key.caller_run_id_},
                                                                                    {"activity id", key.activity_id_},
                                                                                    {"attempt id", key.attempt_id_}}};
  for (auto const& [what, text] : fields) {
    if (auto problem = token_problem(text, max_identifier_bytes)) {
      return std::unexpected(error(error_code::invalid_input, std::format("{} {}", what, *problem)));
    }
  }
  return {};
}

auto as_count(std::uint64_t value) -> std::expected<std::int64_t, error> {
  if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return std::unexpected(error(error_code::invalid_input, "a token count is too large"));
  }
  return static_cast<std::int64_t>(value);
}

/// The state of a Codex call's row: absent, launched, or finished.
enum class codex_row : std::uint8_t { absent, launched, finished };

auto codex_row_of(sqlite3* connection, codex_call_key const& key) -> std::expected<codex_row, error> {
  auto found = first_of(query_rows<codex_row>(
      connection,
      "select finished_at_ms is not null from codex_calls where run_id = ?1 and caller_run_id = ?2 and activity_id = ?3 "
      "and attempt_id = ?4",
      {key.run_id_, key.caller_run_id_, key.activity_id_, key.attempt_id_}, "look for a Codex call",
      [](sqlite3_stmt* row) -> std::expected<codex_row, error> {
        return sqlite3_column_int64(row, 0) != 0 ? codex_row::finished : codex_row::launched;
      }));
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  return found->value_or(codex_row::absent);
}

} // namespace

auto begin_codex_call(database& target, codex_call_key const& key) -> std::expected<void, error> {
  if (auto checked = check_codex_key(key); !checked) {
    return checked;
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a Codex call"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto const state = codex_row_of(*connection, key);
  if (!state) {
    return std::unexpected(state.error());
  }
  if (*state != codex_row::absent) {
    return std::unexpected(error(error_code::record_conflict, "the Codex call is already recorded"));
  }
  if (auto inserted =
          execute(*connection,
                  "insert into codex_calls (run_id, caller_run_id, activity_id, attempt_id, launched_at_ms) "
                  "values (?1, ?2, ?3, ?4, ?5)",
                  {key.run_id_, key.caller_run_id_, key.activity_id_, key.attempt_id_, now_ms()}, "record a Codex call");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  return commit_write(transaction, "record a Codex call");
}

auto finish_codex_call(database& target, codex_call_key const& key, std::uint64_t input_tokens, std::uint64_t output_tokens)
    -> std::expected<void, error> {
  if (auto checked = check_codex_key(key); !checked) {
    return checked;
  }
  auto const input  = as_count(input_tokens);
  auto const output = as_count(output_tokens);
  if (!input || !output) {
    return std::unexpected(!input ? input.error() : output.error());
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "finish a Codex call"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto const state = codex_row_of(*connection, key);
  if (!state) {
    return std::unexpected(state.error());
  }
  if (*state == codex_row::absent) {
    return std::unexpected(error(error_code::invalid_input, "the Codex call was never recorded as launched"));
  }
  if (*state == codex_row::finished) {
    return std::unexpected(error(error_code::record_conflict, "the Codex call is already finished"));
  }
  if (auto updated = execute(*connection,
                             "update codex_calls set input_tokens = ?5, output_tokens = ?6, finished_at_ms = ?7 "
                             "where run_id = ?1 and caller_run_id = ?2 and activity_id = ?3 and attempt_id = ?4",
                             {key.run_id_, key.caller_run_id_, key.activity_id_, key.attempt_id_, *input, *output, now_ms()},
                             "finish a Codex call");
      !updated) {
    return std::unexpected(storage(updated.error()));
  }
  return commit_write(transaction, "finish a Codex call");
}

auto codex_tokens(database& source, std::string_view run_id) -> std::expected<std::uint64_t, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("run id {}", *problem)));
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sums = query_rows_in<std::uint64_t>(
      *connection, "codex_calls",
      "select coalesce(sum(input_tokens + output_tokens), 0) from codex_calls where run_id = ?1 and finished_at_ms is not null",
      {run_id}, "sum the Codex tokens of a run", [](sqlite3_stmt* row) -> std::expected<std::uint64_t, error> {
        return static_cast<std::uint64_t>(std::max<std::int64_t>(0, sqlite3_column_int64(row, 0)));
      });
  if (!sums) {
    return std::unexpected(std::move(sums.error()));
  }
  return sums->empty() ? std::uint64_t{0} : sums->front();
}

// ---------------------------------------------------------------------------
// The progress of running model turns

namespace {

constexpr auto block_types = std::array<std::string_view, 5>{"", "text", "thinking", "redacted_thinking", "tool_use"};

} // namespace

namespace {

constexpr auto turn_vendors = std::array{std::string_view{"anthropic"}, std::string_view{"claude"}, std::string_view{"codex"}};
constexpr auto turn_tool_states =
    std::array{std::string_view{"asked"}, std::string_view{"ran"}, std::string_view{"failed"}, std::string_view{"denied"}};

/// A progress row's content, checked and ready to bind: the tool uses as JSON and the counts as integers or NULL.
struct turn_content_values {
  std::string tools_;
  argument    input_;
  argument    cache_read_;
  argument    cache_write_;
};

auto optional_count(std::optional<std::uint64_t> value) -> std::expected<argument, error> {
  if (!value) {
    return argument{std::monostate{}};
  }
  auto const count = as_count(*value);
  if (!count) {
    return std::unexpected(count.error());
  }
  return argument{*count};
}

auto turn_content(turn_progress_row const& row) -> std::expected<turn_content_values, error> {
  if (std::ranges::find(turn_vendors, std::string_view{row.vendor_}) == turn_vendors.end()) {
    return std::unexpected(error(error_code::invalid_input, "vendor is not anthropic, claude or codex"));
  }
  if (row.text_.size() > max_turn_text_bytes || !sqlite::valid_utf8(row.text_) || row.text_.contains('\0')) {
    return std::unexpected(error(error_code::invalid_input, "text is over 4096 bytes or not UTF-8"));
  }
  if (row.tools_.size() > max_turn_tools) {
    return std::unexpected(error(error_code::invalid_input, "more than 64 tool uses"));
  }
  auto out = json::writer{};
  out.begin_array();
  for (auto const& use : row.tools_) {
    if (auto problem = token_problem(use.tool_, 64)) {
      return std::unexpected(error(error_code::invalid_input, std::format("tool {}", *problem)));
    }
    if (use.target_ &&
        (use.target_->size() > max_turn_target_bytes || !sqlite::valid_utf8(*use.target_) || use.target_->contains('\0'))) {
      return std::unexpected(error(error_code::invalid_input, "a tool target is over 512 bytes or not UTF-8"));
    }
    if (std::ranges::find(turn_tool_states, std::string_view{use.status_}) == turn_tool_states.end()) {
      return std::unexpected(error(error_code::invalid_input, "a tool status is not asked, ran, failed or denied"));
    }
    out.begin_object().key("tool").value(std::string_view{use.tool_}).key("target");
    if (use.target_) {
      out.value(std::string_view{*use.target_});
    } else {
      out.null();
    }
    out.key("status").value(std::string_view{use.status_}).end_object();
  }
  out.end_array();
  auto tools = text_of(out);
  auto input = optional_count(row.input_tokens_);
  auto read  = optional_count(row.cache_read_tokens_);
  auto wrote = optional_count(row.cache_write_tokens_);
  if (!input || !read || !wrote) {
    return std::unexpected(error(error_code::invalid_input, "a token count is too large"));
  }
  return turn_content_values{.tools_ = std::move(tools), .input_ = *input, .cache_read_ = *read, .cache_write_ = *wrote};
}

auto optional_count_of(sqlite3_stmt* row, int column) -> std::optional<std::uint64_t> {
  if (is_null(row, column)) {
    return std::nullopt;
  }
  return static_cast<std::uint64_t>(std::max<std::int64_t>(0, sqlite3_column_int64(row, column)));
}

auto tools_of(std::string_view text) -> std::vector<turn_progress_tool> {
  auto out    = std::vector<turn_progress_tool>{};
  auto parsed = json::document::parse(text);
  if (!parsed) {
    return out;
  }
  auto const array = parsed->root().get_array();
  if (!array) {
    return out;
  }
  for (auto const item : *array) {
    auto use = turn_progress_tool{};
    if (auto const tool = item.at_key("tool").and_then([](json::value v) { return v.get<std::string>(); })) {
      use.tool_ = *tool;
    }
    if (auto const target = item.at_key("target").and_then([](json::value v) { return v.get<std::string>(); })) {
      use.target_ = *target;
    }
    if (auto const status = item.at_key("status").and_then([](json::value v) { return v.get<std::string>(); })) {
      use.status_ = *status;
    }
    out.push_back(std::move(use));
  }
  return out;
}

} // namespace

auto put_turn_progress(database& target, turn_progress_row const& row) -> std::expected<void, error> {
  auto const key = codex_call_key{.run_id_        = row.run_id_,
                                  .caller_run_id_ = row.caller_run_id_,
                                  .activity_id_   = row.activity_id_,
                                  .attempt_id_    = row.attempt_id_};
  if (auto checked = check_codex_key(key); !checked) {
    return checked;
  }
  if (auto problem = token_problem(row.model_, 64)) {
    return std::unexpected(error(error_code::invalid_input, std::format("model {}", *problem)));
  }
  if (std::ranges::find(block_types, std::string_view{row.block_type_}) == block_types.end()) {
    return std::unexpected(error(error_code::invalid_input, "block type is not text, thinking, redacted_thinking or tool_use"));
  }
  auto const tokens = as_count(row.output_tokens_);
  if (!tokens) {
    return std::unexpected(tokens.error());
  }
  auto const content = turn_content(row);
  if (!content) {
    return std::unexpected(content.error());
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a turn's progress"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  if (auto written =
          execute(*connection,
                  "insert into turn_progress (run_id, caller_run_id, activity_id, attempt_id, model, output_tokens, "
                  "block_type, started_at_ms, last_event_at_ms, vendor, text_tail, tools, tools_truncated, "
                  "input_tokens, cache_read_tokens, cache_write_tokens) "
                  "values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16) "
                  "on conflict (run_id, caller_run_id, activity_id, attempt_id) do update set "
                  "output_tokens = excluded.output_tokens, block_type = excluded.block_type, "
                  "last_event_at_ms = excluded.last_event_at_ms, text_tail = excluded.text_tail, "
                  "tools = excluded.tools, tools_truncated = excluded.tools_truncated, "
                  "input_tokens = excluded.input_tokens, cache_read_tokens = excluded.cache_read_tokens, "
                  "cache_write_tokens = excluded.cache_write_tokens",
                  {key.run_id_, key.caller_run_id_, key.activity_id_, key.attempt_id_, std::string_view{row.model_}, *tokens,
                   std::string_view{row.block_type_}, row.started_at_ms_, row.last_event_at_ms_, std::string_view{row.vendor_},
                   std::string_view{row.text_}, std::string_view{content->tools_}, std::int64_t{row.tools_truncated_ ? 1 : 0},
                   content->input_, content->cache_read_, content->cache_write_},
                  "record a turn's progress");
      !written) {
    return std::unexpected(storage(written.error()));
  }
  return commit_write(transaction, "record a turn's progress");
}

auto end_turn_progress(database& target, turn_progress_key const& key) -> std::expected<void, error> {
  if (auto checked = check_codex_key(key); !checked) {
    return checked;
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "end a turn's progress"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  if (auto removed = execute(*connection,
                             "delete from turn_progress where run_id = ?1 and caller_run_id = ?2 and activity_id = ?3 and "
                             "attempt_id = ?4",
                             {key.run_id_, key.caller_run_id_, key.activity_id_, key.attempt_id_}, "end a turn's progress");
      !removed) {
    return std::unexpected(storage(removed.error()));
  }
  return commit_write(transaction, "end a turn's progress");
}

auto turn_progress(database& source, std::string_view run_id) -> std::expected<std::vector<turn_progress_row>, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("run id {}", *problem)));
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  // A store from before migration 0013 has the row's first columns only (a reader never migrates).
  auto const content = has_column(*connection, "turn_progress", "text_tail");
  if (!content) {
    return std::unexpected(content.error());
  }
  auto const columns = *content
                           ? std::string_view{", vendor, text_tail, tools, tools_truncated, input_tokens, cache_read_tokens, "
                                              "cache_write_tokens"}
                           : std::string_view{};
  auto const sql     = std::format("select run_id, caller_run_id, activity_id, attempt_id, model, output_tokens, block_type, "
                                   "started_at_ms, last_event_at_ms{} from turn_progress where run_id = ?1 "
                                   "order by started_at_ms, caller_run_id, activity_id, attempt_id",
                                   columns);
  return query_rows_in<turn_progress_row>(*connection, "turn_progress", sql, {run_id}, "read the progress of a run's turns",
                                          [with = *content](sqlite3_stmt* row) -> std::expected<turn_progress_row, error> {
                                            auto out =
                                                turn_progress_row{.run_id_        = column_text(row, 0),
                                                                  .caller_run_id_ = column_text(row, 1),
                                                                  .activity_id_   = column_text(row, 2),
                                                                  .attempt_id_    = column_text(row, 3),
                                                                  .model_         = column_text(row, 4),
                                                                  .output_tokens_ = static_cast<std::uint64_t>(
                                                                      std::max<std::int64_t>(0, sqlite3_column_int64(row, 5))),
                                                                  .block_type_       = column_text(row, 6),
                                                                  .started_at_ms_    = sqlite3_column_int64(row, 7),
                                                                  .last_event_at_ms_ = sqlite3_column_int64(row, 8)};
                                            if (with) {
                                              out.vendor_             = column_text(row, 9);
                                              out.text_               = column_text(row, 10);
                                              out.tools_              = tools_of(column_text(row, 11));
                                              out.tools_truncated_    = sqlite3_column_int64(row, 12) != 0;
                                              out.input_tokens_       = optional_count_of(row, 13);
                                              out.cache_read_tokens_  = optional_count_of(row, 14);
                                              out.cache_write_tokens_ = optional_count_of(row, 15);
                                            }
                                            return out;
                                          });
}

// ---------------------------------------------------------------------------
// The model calls of a run tree

namespace {

constexpr auto call_kinds    = std::array{std::string_view{"model"}, std::string_view{"agent"}};
constexpr auto call_billings = std::array{std::string_view{"cli_reported"},
                                          std::string_view{"tokens_only"},
                                          std::string_view{"api_list_price"},
                                          std::string_view{"api_unpriced"},
                                          std::string_view{"codex_list_price_estimate"},
                                          std::string_view{"codex_unpriced"},
                                          std::string_view{"subscription"}};
constexpr auto call_origins  = std::array{std::string_view{"real"}, std::string_view{"replay"}, std::string_view{"reuse"}};

auto model_call_problem(model_call_row const& row) -> std::optional<std::string> {
  auto const in = [](auto const& list, std::string_view value) { return std::ranges::find(list, value) != list.end(); };
  if (!in(call_kinds, row.kind_)) {
    return "kind is not model or agent";
  }
  if (!in(turn_vendors, row.vendor_)) {
    return "vendor is not anthropic, claude or codex";
  }
  if (auto problem = token_problem(row.model_, 128)) {
    return std::format("model {}", *problem);
  }
  if (auto problem = token_problem(row.outcome_, 64)) {
    return std::format("outcome {}", *problem);
  }
  if (row.billing_ && !in(call_billings, *row.billing_)) {
    return "billing is not one of the recorded billing values";
  }
  if (!in(call_origins, row.implementation_)) {
    return "implementation is not real, replay or reuse";
  }
  if ((row.implementation_ == "reuse") != (row.source_run_id_ && row.source_activity_id_)) {
    return "a reused call names the run and activity that answered it, and no other call does";
  }
  if (row.source_run_id_.has_value() != row.source_activity_id_.has_value()) {
    return "the source run and the source activity come together";
  }
  for (auto const* source : {&row.source_run_id_, &row.source_activity_id_}) {
    if (*source) {
      if (auto problem = token_problem(**source, max_identifier_bytes)) {
        return std::format("source {}", *problem);
      }
    }
  }
  if (row.cost_usd_ && (!std::isfinite(*row.cost_usd_) || *row.cost_usd_ < 0)) {
    return "cost is negative or not a number";
  }
  if (row.ended_at_ms_ < 0) {
    return "the end time is negative";
  }
  return std::nullopt;
}

} // namespace

auto put_model_call(database& target, model_call_row const& row) -> std::expected<void, error> {
  auto const key = codex_call_key{.run_id_        = row.run_id_,
                                  .caller_run_id_ = row.caller_run_id_,
                                  .activity_id_   = row.activity_id_,
                                  .attempt_id_    = row.attempt_id_};
  if (auto checked = check_codex_key(key); !checked) {
    return checked;
  }
  if (auto problem = model_call_problem(row)) {
    return std::unexpected(error(error_code::invalid_input, *problem));
  }
  auto const input       = optional_count(row.input_tokens_);
  auto const output      = optional_count(row.output_tokens_);
  auto const cache_read  = optional_count(row.cache_read_tokens_);
  auto const cache_write = optional_count(row.cache_write_tokens_);
  auto const latency     = as_count(row.latency_ms_);
  if (!input || !output || !cache_read || !cache_write || !latency) {
    return std::unexpected(error(error_code::invalid_input, "a token count or the latency is too large"));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a model call"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto const present = first_of(query_rows<int>(
      *connection, "select 1 from model_calls where run_id = ?1 and caller_run_id = ?2 and activity_id = ?3 and attempt_id = ?4",
      {key.run_id_, key.caller_run_id_, key.activity_id_, key.attempt_id_}, "look for a model call",
      [](sqlite3_stmt*) -> std::expected<int, error> { return 1; }));
  if (!present) {
    return std::unexpected(present.error());
  }
  if (*present) {
    return std::unexpected(error(error_code::record_conflict, "the model call is already recorded"));
  }
  auto const cost = row.cost_usd_ ? argument{*row.cost_usd_} : argument{std::monostate{}};
  if (auto written = execute(
          *connection,
          "insert into model_calls (run_id, caller_run_id, activity_id, attempt_id, kind, vendor, model, outcome, "
          "input_tokens, output_tokens, cache_read_tokens, cache_write_tokens, cost_usd, billing, latency_ms, "
          "implementation, ended_at_ms, source_run_id, source_activity_id) "
          "values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18, ?19)",
          {key.run_id_, key.caller_run_id_, key.activity_id_, key.attempt_id_, std::string_view{row.kind_},
           std::string_view{row.vendor_}, std::string_view{row.model_}, std::string_view{row.outcome_}, *input, *output,
           *cache_read, *cache_write, cost, nullable(row.billing_), *latency, std::string_view{row.implementation_},
           row.ended_at_ms_ == 0 ? now_ms() : row.ended_at_ms_, nullable(row.source_run_id_), nullable(row.source_activity_id_)},
          "record a model call");
      !written) {
    return std::unexpected(storage(written.error()));
  }
  return commit_write(transaction, "record a model call");
}

auto model_calls(database& source, std::string_view run_id) -> std::expected<std::vector<model_call_row>, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("run id {}", *problem)));
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  // A store written before migration 0016 has no source columns: its calls name no source.
  auto const sourced =
      first_of(query_rows<int>(*connection, "select 1 from pragma_table_info('model_calls') where name = 'source_run_id'", {},
                               "look for the source columns", [](sqlite3_stmt*) -> std::expected<int, error> { return 1; }));
  if (!sourced) {
    return std::unexpected(sourced.error());
  }
  auto const sql = std::format(
      "select run_id, caller_run_id, activity_id, attempt_id, kind, vendor, model, outcome, input_tokens, output_tokens, "
      "cache_read_tokens, cache_write_tokens, cost_usd, billing, latency_ms, implementation, ended_at_ms, {} "
      "from model_calls where run_id = ?1 order by ended_at_ms, caller_run_id, activity_id, attempt_id",
      sourced->has_value() ? "source_run_id, source_activity_id" : "null, null");
  return query_rows_in<model_call_row>(*connection, "model_calls", sql, {run_id}, "read the model calls of a run",
                                       [](sqlite3_stmt* row) -> std::expected<model_call_row, error> {
                                         auto out = model_call_row{.run_id_             = column_text(row, 0),
                                                                   .caller_run_id_      = column_text(row, 1),
                                                                   .activity_id_        = column_text(row, 2),
                                                                   .attempt_id_         = column_text(row, 3),
                                                                   .kind_               = column_text(row, 4),
                                                                   .vendor_             = column_text(row, 5),
                                                                   .model_              = column_text(row, 6),
                                                                   .outcome_            = column_text(row, 7),
                                                                   .input_tokens_       = optional_count_of(row, 8),
                                                                   .output_tokens_      = optional_count_of(row, 9),
                                                                   .cache_read_tokens_  = optional_count_of(row, 10),
                                                                   .cache_write_tokens_ = optional_count_of(row, 11),
                                                                   .billing_            = optional_text(row, 13),
                                                                   .latency_ms_         = static_cast<std::uint64_t>(
                                                                       std::max<std::int64_t>(0, sqlite3_column_int64(row, 14))),
                                                                   .implementation_     = column_text(row, 15),
                                                                   .ended_at_ms_        = sqlite3_column_int64(row, 16),
                                                                   .source_run_id_      = optional_text(row, 17),
                                                                   .source_activity_id_ = optional_text(row, 18)};
                                         if (!is_null(row, 12)) {
                                           out.cost_usd_ = sqlite3_column_double(row, 12);
                                         }
                                         return out;
                                       });
}

namespace {

/// The @p share percentile of @p sorted by nearest rank: the smallest value with at least that share at or below it.
auto nearest_rank(std::vector<std::uint64_t> const& sorted, double share) -> std::optional<std::uint64_t> {
  if (sorted.empty()) {
    return std::nullopt;
  }
  auto const rank = static_cast<std::size_t>(std::ceil(share * static_cast<double>(sorted.size())));
  return sorted[std::clamp<std::size_t>(rank, 1, sorted.size()) - 1];
}

void add_count(std::optional<std::uint64_t>& sum, std::optional<std::uint64_t> value) {
  if (value) {
    sum = sum.value_or(0) + *value;
  }
}

/// What one group has seen: its totals so far and the latencies of its real calls.
struct group_tally {
  model_call_totals          totals_;
  std::vector<std::uint64_t> latencies_;
};

void tally(group_tally& into, model_call_row const& row) {
  if (row.implementation_ == "replay") {
    ++into.totals_.replayed_calls_;
    return;
  }
  if (row.implementation_ == "reuse") {
    ++into.totals_.reused_calls_;
    return;
  }
  auto& totals = into.totals_;
  ++totals.calls_;
  ++totals.outcomes_[row.outcome_];
  add_count(totals.input_tokens_, row.input_tokens_);
  add_count(totals.output_tokens_, row.output_tokens_);
  add_count(totals.cache_read_tokens_, row.cache_read_tokens_);
  add_count(totals.cache_write_tokens_, row.cache_write_tokens_);
  if (row.cost_usd_) {
    totals.cost_usd_ += *row.cost_usd_;
    if (row.billing_ == std::optional<std::string>{"codex_list_price_estimate"}) {
      totals.cost_estimated_usd_ += *row.cost_usd_;
    }
  } else {
    ++totals.unpriced_calls_;
  }
  if (row.billing_ == std::optional<std::string>{"subscription"}) {
    ++totals.subscription_calls_;
  }
  into.latencies_.push_back(row.latency_ms_);
}

auto finish(group_tally& from) -> model_call_totals {
  std::ranges::sort(from.latencies_);
  from.totals_.latency_p50_ms_ = nearest_rank(from.latencies_, 0.50);
  from.totals_.latency_p95_ms_ = nearest_rank(from.latencies_, 0.95);
  return std::move(from.totals_);
}

} // namespace

auto summarize_model_calls(std::span<model_call_row const> rows) -> model_call_metrics {
  auto groups = std::map<std::pair<std::string, std::string>, group_tally>{};
  auto all    = group_tally{};
  for (auto const& row : rows) {
    tally(groups[{row.vendor_, row.model_}], row);
    tally(all, row);
  }
  auto out = model_call_metrics{};
  for (auto& [name, group] : groups) {
    auto entry                             = model_call_group{};
    entry.vendor_                          = name.first;
    entry.model_                           = name.second;
    static_cast<model_call_totals&>(entry) = finish(group);
    out.groups_.push_back(std::move(entry));
  }
  out.total_ = finish(all);
  return out;
}

// ---------------------------------------------------------------------------
// The delivery records

namespace {

auto severity_known(std::string_view text) -> bool {
  return text == "blocking" || text == "major" || text == "minor" || text == "nit";
}

auto action_known(std::string_view text) -> bool {
  return text == "done" || text == "rework_build" || text == "rework_plan" || text == "escalate";
}

auto lens_list_problem(std::vector<std::string> const& lenses) -> std::optional<std::string> {
  if (lenses.size() > 3) {
    return "a review names at most 3 lenses";
  }
  for (auto const& lens : lenses) {
    if (auto problem = token_problem(lens, 32)) {
      return std::format("a lens {}", *problem);
    }
  }
  return std::nullopt;
}

auto write_finding(json::writer& out, review_finding const& finding) -> void {
  out.begin_object()
      .key("severity")
      .value(std::string_view{finding.severity_})
      .key("scope")
      .value(std::string_view{finding.scope_})
      .key("title")
      .value(std::string_view{finding.title_})
      .key("detail")
      .value(std::string_view{finding.detail_});
  if (finding.path_) {
    out.key("path").value(std::string_view{*finding.path_});
  }
  if (finding.line_) {
    out.key("line").value(*finding.line_);
  }
  if (finding.lens_) {
    out.key("lens").value(std::string_view{*finding.lens_});
  }
  out.end_object();
}

auto write_rework(json::writer& out, rework const& value) -> void {
  out.begin_object().key("summary").value(std::string_view{value.summary_}).key("findings").begin_array();
  for (auto const& finding : value.findings_) {
    write_finding(out, finding);
  }
  out.end_array().end_object();
}

auto write_acceptance(json::writer& out, std::vector<check_outcome> const& checks) -> void {
  out.begin_array();
  for (auto const& check : checks) {
    out.begin_object().key("name").value(std::string_view{check.name_}).key("passed").value(check.passed_).end_object();
  }
  out.end_array();
}

auto write_steps(json::writer& out, std::vector<step_outcome> const& steps) -> void {
  out.begin_array();
  for (auto const& step : steps) {
    out.begin_object().key("id").value(std::string_view{step.id_}).key("passed").value(step.passed_);
    if (step.commit_) {
      out.key("commit").value(std::string_view{*step.commit_});
    }
    if (step.failure_) {
      out.key("failure").value(std::string_view{*step.failure_});
    }
    out.end_object();
  }
  out.end_array();
}

auto acceptance_text(std::vector<check_outcome> const& checks) -> std::string {
  json::writer out;
  write_acceptance(out, checks);
  return text_of(out);
}

auto steps_text(std::vector<step_outcome> const& steps) -> std::string {
  json::writer out;
  write_steps(out, steps);
  return text_of(out);
}

auto rework_text(rework const& value) -> std::string {
  json::writer out;
  write_rework(out, value);
  return text_of(out);
}

auto corrupt(std::string_view what) -> error {
  return error(error_code::storage, std::format("a stored {} is not valid", what));
}

auto optional_text(json::value const& item, std::string_view key) -> std::optional<std::string> {
  auto text = item.at_key(key).and_then([](json::value const& v) { return v.get<std::string>(); });
  return text ? std::optional<std::string>{std::move(*text)} : std::nullopt;
}

auto finding_of(json::value const& item) -> std::expected<review_finding, error> {
  auto severity = item.at_key("severity").and_then([](json::value const& v) { return v.get<std::string>(); });
  auto scope    = item.at_key("scope").and_then([](json::value const& v) { return v.get<std::string>(); });
  auto title    = item.at_key("title").and_then([](json::value const& v) { return v.get<std::string>(); });
  auto detail   = item.at_key("detail").and_then([](json::value const& v) { return v.get<std::string>(); });
  if (!severity || !scope || !title || !detail) {
    return std::unexpected(corrupt("finding"));
  }
  auto finding = review_finding{.severity_ = std::move(*severity),
                                .scope_    = std::move(*scope),
                                .title_    = std::move(*title),
                                .detail_   = std::move(*detail),
                                .path_     = optional_text(item, "path"),
                                .line_     = std::nullopt,
                                .lens_     = optional_text(item, "lens")};
  if (auto line = item.at_key("line"); line) {
    auto number = line->get<std::int64_t>();
    if (!number) {
      return std::unexpected(corrupt("finding"));
    }
    finding.line_ = *number;
  }
  return finding;
}

auto rework_of(std::string_view text) -> std::expected<rework, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return std::unexpected(corrupt("rework"));
  }
  auto summary = document->root().at_key("summary").and_then([](json::value const& v) { return v.get<std::string>(); });
  auto list    = document->root().at_key("findings").and_then([](json::value const& v) { return v.get_array(); });
  if (!summary || !list) {
    return std::unexpected(corrupt("rework"));
  }
  auto value = rework{.summary_ = std::move(*summary), .findings_ = {}};
  for (auto const item : *list) {
    auto finding = finding_of(item);
    if (!finding) {
      return std::unexpected(std::move(finding.error()));
    }
    value.findings_.push_back(std::move(*finding));
  }
  return value;
}

auto acceptance_of(std::string_view text) -> std::expected<std::vector<check_outcome>, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return std::unexpected(corrupt("acceptance list"));
  }
  auto list = document->root().get_array();
  if (!list) {
    return std::unexpected(corrupt("acceptance list"));
  }
  auto checks = std::vector<check_outcome>{};
  for (auto const item : *list) {
    auto name   = item.at_key("name").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto passed = item.at_key("passed").and_then([](json::value const& v) { return v.get<bool>(); });
    if (!name || !passed) {
      return std::unexpected(corrupt("acceptance list"));
    }
    checks.push_back(check_outcome{.name_ = std::move(*name), .passed_ = *passed});
  }
  return checks;
}

auto steps_of(std::string_view text) -> std::expected<std::vector<step_outcome>, error> {
  auto document = json::document::parse(text);
  if (!document) {
    return std::unexpected(corrupt("step list"));
  }
  auto list = document->root().get_array();
  if (!list) {
    return std::unexpected(corrupt("step list"));
  }
  auto steps = std::vector<step_outcome>{};
  for (auto const item : *list) {
    auto id     = item.at_key("id").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto passed = item.at_key("passed").and_then([](json::value const& v) { return v.get<bool>(); });
    if (!id || !passed) {
      return std::unexpected(corrupt("step list"));
    }
    steps.push_back(step_outcome{.id_      = std::move(*id),
                                 .passed_  = *passed,
                                 .commit_  = optional_text(item, "commit"),
                                 .failure_ = optional_text(item, "failure")});
  }
  return steps;
}

auto check_writer_identity(std::string_view run_id, std::string_view writer_run_id) -> std::expected<void, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("run id {}", *problem)));
  }
  if (auto problem = token_problem(writer_run_id, max_identifier_bytes)) {
    return std::unexpected(error(error_code::invalid_input, std::format("writer run id {}", *problem)));
  }
  return {};
}

auto check_round(std::int64_t round) -> std::expected<void, error> {
  if (round < 1 || round > max_round) {
    return invalid(std::format("round must be 1 to {}", max_round));
  }
  return {};
}

auto reason_problem(std::string_view reason, bool may_be_empty) -> std::optional<std::string> {
  if (reason.empty() && may_be_empty) {
    return std::nullopt;
  }
  return text_problem(reason, max_delivery_reason_bytes, true);
}

constexpr auto pull_request_columns =
    std::string_view{"run_id, writer_run_id, verdict, reason, title, body, branch, head, sha256, recorded_at_ms"};

auto stored_pull_request_of(sqlite3_stmt* row) -> std::expected<stored_pull_request, error> {
  return stored_pull_request{.run_id_         = column_text(row, 0),
                             .writer_run_id_  = column_text(row, 1),
                             .sha256_         = column_text(row, 8),
                             .recorded_at_ms_ = sqlite3_column_int64(row, 9),
                             .content_        = pull_request{.verdict_ = column_text(row, 2),
                                                             .reason_  = column_text(row, 3),
                                                             .title_   = column_text(row, 4),
                                                             .body_    = column_text(row, 5),
                                                             .branch_  = column_text(row, 6),
                                                             .head_    = sqlite3_column_type(row, 7) == SQLITE_NULL
                                                                             ? std::nullopt
                                                                             : std::optional<std::string>{column_text(row, 7)}}};
}

constexpr auto request_columns =
    std::string_view{"run_id, writer_run_id, prompt, spec_path, branch, shape_name, max_rounds, fix_rounds, attempt_budget, "
                     "budget_micro_usd, max_call_micro_usd, lenses_json, block_on_major, sha256, recorded_at_ms, max_revisions"};

auto stored_delivery_request_of(sqlite3_stmt* row) -> std::expected<stored_delivery_request, error> {
  auto lenses = answers_of(column_text(row, 11));
  if (!lenses) {
    return std::unexpected(std::move(lenses.error()));
  }
  return stored_delivery_request{.run_id_         = column_text(row, 0),
                                 .writer_run_id_  = column_text(row, 1),
                                 .sha256_         = column_text(row, 13),
                                 .recorded_at_ms_ = sqlite3_column_int64(row, 14),
                                 .content_        = delivery_request{.prompt_             = column_text(row, 2),
                                                                     .spec_path_          = column_text(row, 3),
                                                                     .branch_             = column_text(row, 4),
                                                                     .shape_name_         = column_text(row, 5),
                                                                     .max_rounds_         = sqlite3_column_int64(row, 6),
                                                                     .fix_rounds_         = sqlite3_column_int64(row, 7),
                                                                     .max_revisions_      = sqlite3_column_int64(row, 15),
                                                                     .attempt_budget_     = sqlite3_column_int64(row, 8),
                                                                     .budget_micro_usd_   = sqlite3_column_int64(row, 9),
                                                                     .max_call_micro_usd_ = sqlite3_column_int64(row, 10),
                                                                     .lenses_             = std::move(*lenses),
                                                                     .block_on_major_     = sqlite3_column_int64(row, 12) != 0}};
}

constexpr auto decision_columns = std::string_view{
    "run_id, writer_run_id, round, action, reason, blocking, acceptance_json, steps_json, rework_json, sha256, recorded_at_ms"};

auto stored_decision_of(sqlite3_stmt* row) -> std::expected<stored_decision, error> {
  auto acceptance = acceptance_of(column_text(row, 6));
  auto steps      = steps_of(column_text(row, 7));
  if (!acceptance) {
    return std::unexpected(std::move(acceptance.error()));
  }
  if (!steps) {
    return std::unexpected(std::move(steps.error()));
  }
  auto value = decision{.action_     = column_text(row, 3),
                        .reason_     = column_text(row, 4),
                        .blocking_   = sqlite3_column_int64(row, 5),
                        .acceptance_ = std::move(*acceptance),
                        .steps_      = std::move(*steps),
                        .rework_     = std::nullopt};
  if (sqlite3_column_type(row, 8) != SQLITE_NULL) {
    auto sent_back = rework_of(column_text(row, 8));
    if (!sent_back) {
      return std::unexpected(std::move(sent_back.error()));
    }
    value.rework_ = std::move(*sent_back);
  }
  return stored_decision{.run_id_         = column_text(row, 0),
                         .writer_run_id_  = column_text(row, 1),
                         .round_          = sqlite3_column_int64(row, 2),
                         .sha256_         = column_text(row, 9),
                         .recorded_at_ms_ = sqlite3_column_int64(row, 10),
                         .content_        = std::move(value)};
}

constexpr auto review_columns = std::string_view{
    "run_id, writer_run_id, round, actor, summary, lenses_json, truncated, files_changed, sha256, recorded_at_ms"};

/// The findings of a review, in position order.
auto findings_of(sqlite3* connection, std::string_view run_id, std::string_view writer_run_id, std::int64_t round)
    -> std::expected<std::vector<review_finding>, error> {
  return query_rows<review_finding>(
      connection,
      "select severity, scope, title, detail, path, line, lens from review_findings where run_id = ?1 and writer_run_id = ?2 "
      "and round = ?3 order by position",
      {run_id, writer_run_id, round}, "read the findings of a review",
      [](sqlite3_stmt* row) -> std::expected<review_finding, error> {
        auto const text_or_none = [&](int column) {
          return sqlite3_column_type(row, column) == SQLITE_NULL ? std::nullopt
                                                                 : std::optional<std::string>{column_text(row, column)};
        };
        return review_finding{.severity_ = column_text(row, 0),
                              .scope_    = column_text(row, 1),
                              .title_    = column_text(row, 2),
                              .detail_   = column_text(row, 3),
                              .path_     = text_or_none(4),
                              .line_     = sqlite3_column_type(row, 5) == SQLITE_NULL
                                               ? std::nullopt
                                               : std::optional<std::int64_t>{sqlite3_column_int64(row, 5)},
                              .lens_     = text_or_none(6)};
      });
}

} // namespace

auto validate(delivery_request const& value) -> std::expected<void, error> {
  if (auto problem = text_problem(value.prompt_, max_request_prompt_bytes, true)) {
    return invalid(std::format("prompt {}", *problem));
  }
  if (auto problem = token_problem(value.spec_path_, max_request_path_bytes)) {
    return invalid(std::format("spec_path {}", *problem));
  }
  if (auto problem = token_problem(value.branch_, max_branch_bytes)) {
    return invalid(std::format("branch {}", *problem));
  }
  if (auto problem = text_problem(value.shape_name_, max_request_shape_bytes, false)) {
    return invalid(std::format("shape_name {}", *problem));
  }
  if (value.max_rounds_ < 1 || value.max_rounds_ > 5) {
    return invalid("max_rounds must be 1 to 5");
  }
  if (value.fix_rounds_ < 0 || value.fix_rounds_ > 3) {
    return invalid("fix_rounds must be 0 to 3");
  }
  if (value.max_revisions_ < 0 || value.max_revisions_ > 8) {
    return invalid("max_revisions must be 0 to 8");
  }
  if (value.attempt_budget_ < 1 || value.attempt_budget_ > 4096) {
    return invalid("attempt_budget must be 1 to 4096");
  }
  if (value.budget_micro_usd_ < 1 || value.budget_micro_usd_ > max_request_budget_micro_usd) {
    return invalid(std::format("budget_micro_usd must be 1 to {}", max_request_budget_micro_usd));
  }
  if (value.max_call_micro_usd_ < 1 || value.max_call_micro_usd_ > max_request_call_micro_usd) {
    return invalid(std::format("max_call_micro_usd must be 1 to {}", max_request_call_micro_usd));
  }
  if (value.lenses_.empty() || value.lenses_.size() > 3) {
    return invalid("lenses must be 1 to 3 names");
  }
  for (auto const& lens : value.lenses_) {
    if (auto problem = token_problem(lens, 32)) {
      return invalid(std::format("a lens {}", *problem));
    }
  }
  return {};
}

auto validate(pull_request const& value) -> std::expected<void, error> {
  if (value.verdict_ != "done" && value.verdict_ != "escalated") {
    return invalid("verdict must be done or escalated");
  }
  if (auto problem = reason_problem(value.reason_, true)) {
    return invalid(std::format("reason {}", *problem));
  }
  if (auto problem = text_problem(value.title_, max_pull_request_title_bytes, false)) {
    return invalid(std::format("title {}", *problem));
  }
  if (auto problem = text_problem(value.body_, max_pull_request_body_bytes, true)) {
    return invalid(std::format("body {}", *problem));
  }
  if (auto problem = token_problem(value.branch_, max_branch_bytes)) {
    return invalid(std::format("branch {}", *problem));
  }
  if (value.head_ && !lower_hex_commit(*value.head_)) {
    return invalid("head must be 40 lowercase hex digits");
  }
  return {};
}

auto validate(review_finding const& value) -> std::expected<void, error> {
  if (!severity_known(value.severity_)) {
    return invalid("severity must be blocking, major, minor or nit");
  }
  if (value.scope_ != "build" && value.scope_ != "plan") {
    return invalid("scope must be build or plan");
  }
  if (auto problem = text_problem(value.title_, 200, false)) {
    return invalid(std::format("title {}", *problem));
  }
  if (auto problem = text_problem(value.detail_, 2000, true)) {
    return invalid(std::format("detail {}", *problem));
  }
  if (value.path_) {
    if (auto problem = token_problem(*value.path_, 256)) {
      return invalid(std::format("path {}", *problem));
    }
  }
  if (value.line_ && (*value.line_ < 1 || *value.line_ > 10'000'000)) {
    return invalid("line must be 1 to 10000000");
  }
  if (value.lens_) {
    if (auto problem = token_problem(*value.lens_, 32)) {
      return invalid(std::format("lens {}", *problem));
    }
  }
  return {};
}

auto validate(review const& value) -> std::expected<void, error> {
  if (auto problem = token_problem(value.actor_, 96); problem || value.actor_.size() < 3) {
    return invalid("actor must be 3 to 96 bytes of name@version");
  }
  if (auto problem = text_problem(value.summary_, 2000, true)) {
    return invalid(std::format("summary {}", *problem));
  }
  if (auto problem = lens_list_problem(value.lenses_)) {
    return invalid(*problem);
  }
  if (value.files_changed_ && (*value.files_changed_ < 0 || *value.files_changed_ > 1'000'000)) {
    return invalid("files changed must be 0 to 1000000");
  }
  if (value.findings_.size() > max_findings) {
    return invalid(std::format("a review holds at most {} findings", max_findings));
  }
  for (auto const& [index, finding] : std::views::enumerate(value.findings_)) {
    if (auto valid = validate(finding); !valid) {
      return invalid(std::format("findings[{}]: {}", index + 1, valid.error().message()));
    }
  }
  return {};
}

auto validate(decision const& value) -> std::expected<void, error> {
  if (!action_known(value.action_)) {
    return invalid("action must be done, rework_build, rework_plan or escalate");
  }
  if (auto problem = reason_problem(value.reason_, false)) {
    return invalid(std::format("reason {}", *problem));
  }
  if (value.blocking_ < 0 || value.blocking_ > static_cast<std::int64_t>(max_findings)) {
    return invalid(std::format("blocking must be 0 to {}", max_findings));
  }
  if (value.acceptance_.size() > max_acceptance_checks) {
    return invalid(std::format("a decision records at most {} acceptance checks", max_acceptance_checks));
  }
  for (auto const& check : value.acceptance_) {
    if (auto problem = token_problem(check.name_, 64)) {
      return invalid(std::format("an acceptance check name {}", *problem));
    }
  }
  if (value.steps_.size() > max_decision_steps) {
    return invalid(std::format("a decision records at most {} steps", max_decision_steps));
  }
  for (auto const& step : value.steps_) {
    if (auto problem = token_problem(step.id_, 64)) {
      return invalid(std::format("a step id {}", *problem));
    }
    if (step.commit_) {
      if (auto problem = token_problem(*step.commit_, 64)) {
        return invalid(std::format("a step commit {}", *problem));
      }
    }
    if (step.failure_) {
      if (auto problem = token_problem(*step.failure_, 64)) {
        return invalid(std::format("a step failure {}", *problem));
      }
    }
  }
  if (value.rework_) {
    if (auto problem = text_problem(value.rework_->summary_, 2000, true)) {
      return invalid(std::format("rework summary {}", *problem));
    }
    if (value.rework_->findings_.empty() || value.rework_->findings_.size() > max_findings) {
      return invalid(std::format("a rework holds 1 to {} findings", max_findings));
    }
    for (auto const& [index, finding] : std::views::enumerate(value.rework_->findings_)) {
      if (auto valid = validate(finding); !valid) {
        return invalid(std::format("rework findings[{}]: {}", index + 1, valid.error().message()));
      }
    }
  }
  if (canonical(value).size() > max_decision_bytes) {
    return invalid(std::format("a decision must fit {} bytes", max_decision_bytes));
  }
  return {};
}

auto canonical(delivery_request const& value) -> std::string {
  json::writer out;
  out.begin_object()
      .key("prompt")
      .value(std::string_view{value.prompt_})
      .key("spec_path")
      .value(std::string_view{value.spec_path_})
      .key("branch")
      .value(std::string_view{value.branch_})
      .key("shape_name")
      .value(std::string_view{value.shape_name_})
      .key("max_rounds")
      .value(value.max_rounds_)
      .key("fix_rounds")
      .value(value.fix_rounds_)
      .key("max_revisions")
      .value(value.max_revisions_)
      .key("attempt_budget")
      .value(value.attempt_budget_)
      .key("budget_micro_usd")
      .value(value.budget_micro_usd_)
      .key("max_call_micro_usd")
      .value(value.max_call_micro_usd_)
      .key("lenses")
      .begin_array();
  for (auto const& lens : value.lenses_) {
    out.value(std::string_view{lens});
  }
  out.end_array().key("block_on_major").value(value.block_on_major_).end_object();
  return text_of(out);
}

auto digest(delivery_request const& value) -> std::string {
  return digest_of(canonical(value));
}

auto canonical(pull_request const& value) -> std::string {
  json::writer out;
  out.begin_object()
      .key("verdict")
      .value(std::string_view{value.verdict_})
      .key("reason")
      .value(std::string_view{value.reason_})
      .key("title")
      .value(std::string_view{value.title_})
      .key("body")
      .value(std::string_view{value.body_})
      .key("branch")
      .value(std::string_view{value.branch_});
  if (value.head_) {
    out.key("head").value(std::string_view{*value.head_});
  }
  out.end_object();
  return text_of(out);
}

auto digest(pull_request const& value) -> std::string {
  return digest_of(canonical(value));
}

auto canonical(review const& value) -> std::string {
  json::writer out;
  out.begin_object()
      .key("actor")
      .value(std::string_view{value.actor_})
      .key("summary")
      .value(std::string_view{value.summary_})
      .key("lenses")
      .begin_array();
  for (auto const& lens : value.lenses_) {
    out.value(std::string_view{lens});
  }
  out.end_array().key("truncated").value(value.truncated_);
  if (value.files_changed_) {
    out.key("files_changed").value(*value.files_changed_);
  }
  out.key("findings").begin_array();
  for (auto const& finding : value.findings_) {
    write_finding(out, finding);
  }
  out.end_array().end_object();
  return text_of(out);
}

auto digest(review const& value) -> std::string {
  return digest_of(canonical(value));
}

auto canonical(decision const& value) -> std::string {
  json::writer out;
  out.begin_object()
      .key("action")
      .value(std::string_view{value.action_})
      .key("reason")
      .value(std::string_view{value.reason_})
      .key("blocking")
      .value(value.blocking_)
      .key("acceptance");
  write_acceptance(out, value.acceptance_);
  out.key("steps");
  write_steps(out, value.steps_);
  if (value.rework_) {
    out.key("rework");
    write_rework(out, *value.rework_);
  }
  out.end_object();
  return text_of(out);
}

auto digest(decision const& value) -> std::string {
  return digest_of(canonical(value));
}

auto put_delivery_request(database& target, std::string_view run_id, std::string_view writer_run_id,
                          delivery_request const& value) -> std::expected<put_result, error> {
  if (auto checked = check_writer_identity(run_id, writer_run_id); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a delivery request"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = find_digest(*connection, "select sha256 from delivery_requests where run_id = ?1 and writer_run_id = ?2",
                            {run_id, writer_run_id}, "look for the delivery request");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (**stored == sha256) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict("the delivery request", std::format("run {} by writer {}", run_id, writer_run_id));
  }
  auto const lenses = string_list_text(value.lenses_);
  if (auto inserted =
          execute(*connection,
                  "insert into delivery_requests (run_id, writer_run_id, prompt, spec_path, branch, shape_name, "
                  "max_rounds, fix_rounds, max_revisions, attempt_budget, budget_micro_usd, max_call_micro_usd, "
                  "lenses_json, block_on_major, sha256, recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, "
                  "?10, ?11, ?12, ?13, ?14, ?15, ?16)",
                  {run_id, writer_run_id, std::string_view{value.prompt_}, std::string_view{value.spec_path_},
                   std::string_view{value.branch_}, std::string_view{value.shape_name_}, value.max_rounds_, value.fix_rounds_,
                   value.max_revisions_, value.attempt_budget_, value.budget_micro_usd_, value.max_call_micro_usd_,
                   std::string_view{lenses}, std::int64_t{value.block_on_major_ ? 1 : 0}, std::string_view{sha256}, now_ms()},
                  "record a delivery request");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record a delivery request"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto put_pull_request(database& target, std::string_view run_id, std::string_view writer_run_id, pull_request const& value)
    -> std::expected<put_result, error> {
  if (auto checked = check_writer_identity(run_id, writer_run_id); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a pull request"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = find_digest(*connection, "select sha256 from pull_requests where run_id = ?1 and writer_run_id = ?2",
                            {run_id, writer_run_id}, "look for the pull request");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (**stored == sha256) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict("the pull request", std::format("run {} by writer {}", run_id, writer_run_id));
  }
  auto const head = value.head_ ? std::string_view{*value.head_} : std::string_view{};
  if (value.head_) {
    if (auto inserted =
            execute(*connection,
                    "insert into pull_requests (run_id, writer_run_id, verdict, reason, title, body, branch, head, sha256, "
                    "recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
                    {run_id, writer_run_id, std::string_view{value.verdict_}, std::string_view{value.reason_},
                     std::string_view{value.title_}, std::string_view{value.body_}, std::string_view{value.branch_}, head,
                     std::string_view{sha256}, now_ms()},
                    "record a pull request");
        !inserted) {
      return std::unexpected(storage(inserted.error()));
    }
  } else if (auto inserted =
                 execute(*connection,
                         "insert into pull_requests (run_id, writer_run_id, verdict, reason, title, body, branch, sha256, "
                         "recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)",
                         {run_id, writer_run_id, std::string_view{value.verdict_}, std::string_view{value.reason_},
                          std::string_view{value.title_}, std::string_view{value.body_}, std::string_view{value.branch_},
                          std::string_view{sha256}, now_ms()},
                         "record a pull request");
             !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record a pull request"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto put_review(database& target, std::string_view run_id, std::string_view writer_run_id, std::int64_t round,
                review const& value) -> std::expected<put_result, error> {
  if (auto checked = check_writer_identity(run_id, writer_run_id); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto checked = check_round(round); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a review"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = find_digest(*connection, "select sha256 from reviews where run_id = ?1 and writer_run_id = ?2 and round = ?3",
                            {run_id, writer_run_id, round}, "look for the review");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (**stored == sha256) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict(std::format("the review of round {}", round), std::format("run {} by writer {}", run_id, writer_run_id));
  }
  auto const lenses = string_list_text(value.lenses_);
  auto const files  = value.files_changed_.value_or(-1);
  // A review that does not say how many files it reviewed leaves the column null.
  if (value.files_changed_) {
    if (auto inserted =
            execute(*connection,
                    "insert into reviews (run_id, writer_run_id, round, actor, summary, lenses_json, truncated, files_changed, "
                    "sha256, recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
                    {run_id, writer_run_id, round, std::string_view{value.actor_}, std::string_view{value.summary_},
                     std::string_view{lenses}, std::int64_t{value.truncated_ ? 1 : 0}, files, std::string_view{sha256}, now_ms()},
                    "record a review");
        !inserted) {
      return std::unexpected(storage(inserted.error()));
    }
  } else if (auto inserted =
                 execute(*connection,
                         "insert into reviews (run_id, writer_run_id, round, actor, summary, lenses_json, truncated, sha256, "
                         "recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)",
                         {run_id, writer_run_id, round, std::string_view{value.actor_}, std::string_view{value.summary_},
                          std::string_view{lenses}, std::int64_t{value.truncated_ ? 1 : 0}, std::string_view{sha256}, now_ms()},
                         "record a review");
             !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  for (auto const& [index, finding] : std::views::enumerate(value.findings_)) {
    auto const position = static_cast<std::int64_t>(index + 1);
    auto const none     = std::string_view{};
    // Optional columns are written as null, so a finding without a path or a line has none.
    auto const path = finding.path_ ? std::string_view{*finding.path_} : none;
    auto const lens = finding.lens_ ? std::string_view{*finding.lens_} : none;
    auto const line = finding.line_.value_or(0);
    if (auto inserted = execute(
            *connection,
            "insert into review_findings (run_id, writer_run_id, round, position, severity, scope, title, detail, path, line, "
            "lens) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, nullif(?9, ''), nullif(?10, 0), nullif(?11, ''))",
            {run_id, writer_run_id, round, position, std::string_view{finding.severity_}, std::string_view{finding.scope_},
             std::string_view{finding.title_}, std::string_view{finding.detail_}, path, line, lens},
            "record a finding");
        !inserted) {
      return std::unexpected(storage(inserted.error()));
    }
  }
  if (auto committed = commit_write(transaction, "record a review"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto put_decision(database& target, std::string_view run_id, std::string_view writer_run_id, std::int64_t round,
                  decision const& value) -> std::expected<put_result, error> {
  if (auto checked = check_writer_identity(run_id, writer_run_id); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto checked = check_round(round); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a decision"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = find_digest(*connection, "select sha256 from decisions where run_id = ?1 and writer_run_id = ?2 and round = ?3",
                            {run_id, writer_run_id, round}, "look for the decision");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (**stored == sha256) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict(std::format("the decision of round {}", round), std::format("run {} by writer {}", run_id, writer_run_id));
  }
  auto const acceptance = acceptance_text(value.acceptance_);
  auto const steps      = steps_text(value.steps_);
  auto const rework     = value.rework_ ? rework_text(*value.rework_) : std::string{};
  // A decision that sent nothing back leaves rework_json null.
  if (auto inserted = execute(*connection,
                              "insert into decisions (run_id, writer_run_id, round, action, reason, blocking, acceptance_json, "
                              "steps_json, rework_json, sha256, recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, "
                              "nullif(?9, ''), ?10, ?11)",
                              {run_id, writer_run_id, round, std::string_view{value.action_}, std::string_view{value.reason_},
                               value.blocking_, std::string_view{acceptance}, std::string_view{steps}, std::string_view{rework},
                               std::string_view{sha256}, now_ms()},
                              "record a decision");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record a decision"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto list_delivery_requests(database& source, std::string_view run_id, std::optional<std::string_view> writer_run_id)
    -> std::expected<std::vector<stored_delivery_request>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto all = query_rows_in<stored_delivery_request>(
      *connection, "delivery_requests",
      std::format("select {} from delivery_requests where run_id = ?1 order by recorded_at_ms, writer_run_id", request_columns),
      {run_id}, "list delivery requests", stored_delivery_request_of);
  if (all && writer_run_id) {
    std::erase_if(*all, [&](stored_delivery_request const& item) { return item.writer_run_id_ != *writer_run_id; });
  }
  return all;
}

auto list_pull_requests(database& source, std::string_view run_id, std::optional<std::string_view> writer_run_id)
    -> std::expected<std::vector<stored_pull_request>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto all = query_rows_in<stored_pull_request>(
      *connection, "pull_requests",
      std::format("select {} from pull_requests where run_id = ?1 order by recorded_at_ms, writer_run_id", pull_request_columns),
      {run_id}, "list pull requests", stored_pull_request_of);
  if (all && writer_run_id) {
    std::erase_if(*all, [&](stored_pull_request const& item) { return item.writer_run_id_ != *writer_run_id; });
  }
  return all;
}

auto list_reviews(database& source, std::string_view run_id, std::optional<std::string_view> writer_run_id,
                  std::optional<std::int64_t> round) -> std::expected<std::vector<stored_review>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto rows = query_rows_in<stored_review>(
      *connection, "reviews",
      std::format("select {} from reviews where run_id = ?1 order by round, recorded_at_ms, writer_run_id", review_columns),
      {run_id}, "list reviews", [](sqlite3_stmt* row) -> std::expected<stored_review, error> {
        auto lenses = answers_of(column_text(row, 5));
        if (!lenses) {
          return std::unexpected(std::move(lenses.error()));
        }
        return stored_review{.run_id_         = column_text(row, 0),
                             .writer_run_id_  = column_text(row, 1),
                             .round_          = sqlite3_column_int64(row, 2),
                             .sha256_         = column_text(row, 8),
                             .recorded_at_ms_ = sqlite3_column_int64(row, 9),
                             .content_ = review{.actor_         = column_text(row, 3),
                                                .summary_       = column_text(row, 4),
                                                .lenses_        = std::move(*lenses),
                                                .truncated_     = sqlite3_column_int64(row, 6) != 0,
                                                .files_changed_ = sqlite3_column_type(row, 7) == SQLITE_NULL
                                                                      ? std::nullopt
                                                                      : std::optional<std::int64_t>{sqlite3_column_int64(row, 7)},
                                                .findings_      = {}}};
      });
  if (!rows) {
    return rows;
  }
  std::erase_if(*rows, [&](stored_review const& item) {
    return (writer_run_id && item.writer_run_id_ != *writer_run_id) || (round && item.round_ != *round);
  });
  for (auto& item : *rows) {
    auto findings = findings_of(*connection, item.run_id_, item.writer_run_id_, item.round_);
    if (!findings) {
      return std::unexpected(std::move(findings.error()));
    }
    item.content_.findings_ = std::move(*findings);
  }
  return rows;
}

auto list_decisions(database& source, std::string_view run_id, std::optional<std::string_view> writer_run_id,
                    std::optional<std::int64_t> round) -> std::expected<std::vector<stored_decision>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto rows = query_rows_in<stored_decision>(
      *connection, "decisions",
      std::format("select {} from decisions where run_id = ?1 order by round, recorded_at_ms, writer_run_id", decision_columns),
      {run_id}, "list decisions", stored_decision_of);
  if (rows) {
    std::erase_if(*rows, [&](stored_decision const& item) {
      return (writer_run_id && item.writer_run_id_ != *writer_run_id) || (round && item.round_ != *round);
    });
  }
  return rows;
}

auto list_delivery_writers(database& source, std::string_view run_id) -> std::expected<std::vector<std::string>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  using first_write = std::pair<std::int64_t, std::string>;
  auto found        = std::vector<first_write>{};
  for (auto const* table : {"delivery_requests", "pull_requests", "reviews", "decisions"}) {
    auto rows = query_rows_in<first_write>(
        *connection, table,
        std::format("select min(recorded_at_ms), writer_run_id from {} where run_id = ?1 group by writer_run_id", table),
        {run_id}, "list the writers of the delivery records", [](sqlite3_stmt* row) -> std::expected<first_write, error> {
          return first_write{sqlite3_column_int64(row, 0), column_text(row, 1)};
        });
    if (!rows) {
      return std::unexpected(std::move(rows.error()));
    }
    for (auto& entry : *rows) {
      if (auto const same = std::ranges::find(found, entry.second, &first_write::second); same != found.end()) {
        same->first = std::min(same->first, entry.first);
      } else {
        found.push_back(std::move(entry));
      }
    }
  }
  std::ranges::sort(found);
  auto writers = std::vector<std::string>{};
  for (auto& entry : found) {
    writers.push_back(std::move(entry.second));
  }
  return writers;
}

// ---------------------------------------------------------------------------
// The spec record

namespace {

auto lower_hex(std::string_view text) -> bool {
  return std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

auto blob_ok(std::string_view text) -> bool {
  return (text.size() == 40 || text.size() == 64) && lower_hex(text);
}

auto comment_id_ok(std::string_view text) -> bool {
  return !text.empty() && text.size() <= 32 && std::ranges::all_of(text, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

auto requirement_ok(std::string_view text) -> bool {
  return !text.empty() && text.size() <= 64 && std::ranges::all_of(text, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

/// A relative path: 1 to 256 bytes of UTF-8 on one line, not absolute, with no `..` segment.
auto path_problem(std::string_view text) -> std::optional<std::string> {
  if (auto problem = text_problem(text, 256, false)) {
    return problem;
  }
  if (text.front() == '/') {
    return "must be relative";
  }
  for (auto const segment : std::views::split(text, '/')) {
    if (std::string_view{segment.begin(), segment.end()} == "..") {
      return "must not hold a '..' segment";
    }
  }
  return std::nullopt;
}

/// A quote: UTF-8 without a NUL, at most 2 KiB. It may be empty (an empty line) and may hold any other character.
auto quote_problem(std::string_view text) -> std::optional<std::string> {
  if (text.size() > max_quote_bytes) {
    return std::format("must be at most {} bytes", max_quote_bytes);
  }
  if (!sqlite::valid_utf8(text) || text.contains('\0')) {
    return "must be UTF-8 without a NUL";
  }
  return std::nullopt;
}

auto comment_problem(spec_comment const& item) -> std::optional<std::string> {
  if (!comment_id_ok(item.id_)) {
    return "id must be 1 to 32 characters of a-z, 0-9, '.', '_' and '-'";
  }
  if (item.kind_ != "delete" && item.kind_ != "insert" && item.kind_ != "replace" && item.kind_ != "remark") {
    return "kind must be delete, insert, replace or remark";
  }
  if (item.first_line_ < 1 || item.last_line_ < item.first_line_ || item.last_line_ > max_spec_line) {
    return "lines must be 1 <= start <= end";
  }
  if (auto problem = quote_problem(item.quote_)) {
    return std::format("quote {}", *problem);
  }
  if (item.requirement_id_ && !requirement_ok(*item.requirement_id_)) {
    return "requirement_id must be 1 to 64 characters of letters, digits, '.', '_' and '-'";
  }
  if (!(item.kind_ == "delete" && item.text_.empty())) {
    if (auto problem = text_problem(item.text_, max_comment_text_bytes, true)) {
      return std::format("text {}", *problem);
    }
  }
  if (item.kind_ == "insert" || item.kind_ == "replace") {
    if (!item.replacement_) {
      return std::format("a {} comment needs a replacement", item.kind_);
    }
    if (auto problem = text_problem(*item.replacement_, max_replacement_bytes, true)) {
      return std::format("replacement {}", *problem);
    }
  } else if (item.replacement_) {
    return std::format("replacement is refused for a {} comment", item.kind_);
  }
  return std::nullopt;
}

auto batch_text(spec_batch const& value, bool with_id) -> std::string {
  json::writer out;
  out.begin_object().key("actor_kind").value(std::string_view{value.actor_kind_});
  if (with_id) {
    out.key("batch_id").value(std::string_view{value.batch_id_});
  }
  out.key("blob").value(std::string_view{value.blob_}).key("by_claimed").value(std::string_view{value.by_claimed_});
  out.key("comments").begin_array();
  for (auto const& item : value.comments_) {
    out.begin_object().key("id").value(std::string_view{item.id_}).key("kind").value(std::string_view{item.kind_});
    out.key("lines").begin_object().key("end").value(item.last_line_).key("start").value(item.first_line_).end_object();
    out.key("quote").value(std::string_view{item.quote_});
    if (item.replacement_) {
      out.key("replacement").value(std::string_view{*item.replacement_});
    }
    if (item.requirement_id_) {
      out.key("requirement_id").value(std::string_view{*item.requirement_id_});
    }
    out.key("text").value(std::string_view{item.text_}).end_object();
  }
  out.end_array().key("gate_key").value(std::string_view{value.gate_key_});
  out.key("gate_run_id").value(std::string_view{value.gate_run_id_}).key("spec_path").value(std::string_view{value.spec_path_});
  out.key("version").value(std::int64_t{1}).end_object();
  return text_of(out);
}

auto verdict_ok(std::string_view text) -> bool {
  return text == "applied" || text == "declined" || text == "answered";
}

/// Checks the version's fields.
auto validate(spec_version_record const& value) -> std::expected<void, error> {
  if (auto problem = path_problem(value.path_)) {
    return invalid(std::format("spec path {}", *problem));
  }
  if (!blob_ok(value.blob_)) {
    return invalid("blob must be 40 or 64 lowercase hexadecimal digits");
  }
  if (value.text_.size() > max_spec_bytes) {
    return invalid(std::format("the spec is more than {} bytes", max_spec_bytes));
  }
  if (!sqlite::valid_utf8(value.text_) || value.text_.contains('\0')) {
    return invalid("the spec must be UTF-8 without a NUL");
  }
  if (value.bytes_ != static_cast<std::int64_t>(value.text_.size())) {
    return invalid("bytes must be the size of the text");
  }
  if (value.line_count_ != count_lines(value.text_)) {
    return invalid("lines must be the number of lines of the text");
  }
  return {};
}

auto validate(spec_answered const& value) -> std::expected<void, error> {
  if (value.batch_id_.size() != 64 || !lower_hex(value.batch_id_)) {
    return invalid("answered batch id must be 64 lowercase hexadecimal digits");
  }
  if (value.answers_.empty() || value.answers_.size() > max_batch_comments) {
    return invalid(std::format("answers must be 1 to {}", max_batch_comments));
  }
  std::set<std::string_view> seen;
  for (auto const& [index, item] : std::views::enumerate(value.answers_)) {
    auto const where = std::format("answers[{}]", index + 1);
    if (!comment_id_ok(item.comment_id_)) {
      return invalid(std::format("{} id must be 1 to 32 characters of a-z, 0-9, '.', '_' and '-'", where));
    }
    if (!seen.insert(item.comment_id_).second) {
      return invalid(std::format("{} repeats the id {}", where, item.comment_id_));
    }
    if (!verdict_ok(item.verdict_)) {
      return invalid(std::format("{} verdict must be applied, declined or answered", where));
    }
    if (auto problem = text_problem(item.text_, max_answer_bytes, true)) {
      return invalid(std::format("{} text {}", where, *problem));
    }
  }
  return {};
}

/// The answers a version holds, by comment identifier.
auto sorted(std::vector<spec_answer> answers) -> std::vector<spec_answer> {
  std::ranges::sort(answers, {}, &spec_answer::comment_id_);
  return answers;
}

auto same_answers(std::vector<spec_answer> const& left, std::vector<spec_answer> const& right) -> bool {
  auto const a = sorted(left);
  auto const b = sorted(right);
  return std::ranges::equal(a, b, [](spec_answer const& x, spec_answer const& y) {
    return x.comment_id_ == y.comment_id_ && x.verdict_ == y.verdict_ && x.text_ == y.text_;
  });
}

auto closed() -> std::unexpected<error> {
  return std::unexpected(error(error_code::store_unavailable, "the store is closed"));
}

auto read_answers(sqlite3* connection, std::string_view run_id, std::string_view conductor, std::int64_t revision)
    -> std::expected<std::vector<spec_answer>, error> {
  std::vector<spec_answer> answers;
  auto read = select(connection,
                     "select a.comment_id, a.verdict, a.text from spec_answers a join spec_comments c on c.run_id = a.run_id "
                     "and c.batch_id = a.batch_id and c.comment_id = a.comment_id "
                     "where a.run_id = ?1 and a.conductor_run_id = ?2 and a.revision = ?3 order by c.position",
                     {run_id, conductor, revision}, "read the answers of a spec version", [&](sqlite3_stmt* row) {
                       answers.push_back(spec_answer{
                           .comment_id_ = column_text(row, 0), .verdict_ = column_text(row, 1), .text_ = column_text(row, 2)});
                     });
  if (!read) {
    return std::unexpected(std::move(read.error()));
  }
  return answers;
}

/// Reads one version, with its answers.
auto load_version(sqlite3* connection, std::string_view run_id, std::string_view conductor, std::optional<std::int64_t> revision)
    -> std::expected<std::optional<stored_spec_version>, error> {
  std::optional<stored_spec_version> found;
  auto const* sql  = revision
                         ? "select revision, path, blob, bytes, line_count, text, batch_id, recorded_at_ms from spec_versions "
                           "where run_id = ?1 and conductor_run_id = ?2 and revision = ?3"
                         : "select revision, path, blob, bytes, line_count, text, batch_id, recorded_at_ms from spec_versions "
                           "where run_id = ?1 and conductor_run_id = ?2 order by revision desc limit 1";
  auto const  each = [&](sqlite3_stmt* row) {
    found = stored_spec_version{.run_id_           = std::string{run_id},
                                .conductor_run_id_ = std::string{conductor},
                                .revision_         = sqlite3_column_int64(row, 0),
                                .content_          = {.path_       = column_text(row, 1),
                                                      .blob_       = column_text(row, 2),
                                                      .bytes_      = sqlite3_column_int64(row, 3),
                                                      .line_count_ = sqlite3_column_int64(row, 4),
                                                      .text_       = column_text(row, 5)},
                                .batch_id_         = optional_text(row, 6),
                                .answers_          = {},
                                .recorded_at_ms_   = sqlite3_column_int64(row, 7)};
  };
  auto read = revision ? select(connection, sql, {run_id, conductor, *revision}, "read a spec version", each)
                       : select(connection, sql, {run_id, conductor}, "read a spec version", each);
  if (!read) {
    return std::unexpected(std::move(read.error()));
  }
  if (found) {
    auto answers = read_answers(connection, run_id, conductor, found->revision_);
    if (!answers) {
      return std::unexpected(std::move(answers.error()));
    }
    found->answers_ = std::move(*answers);
  }
  return found;
}

auto corrupt_spec(std::string message) -> std::unexpected<error> {
  return std::unexpected(error(error_code::storage, std::move(message)));
}

/// Reads one batch of a conductor and checks it against its canonical form and its identifier.
auto load_batch(sqlite3* connection, std::string_view run_id, std::string_view conductor, std::string_view id)
    -> std::expected<std::optional<stored_spec_batch>, error> {
  std::optional<stored_spec_batch> found;
  std::int64_t                     count = 0;
  if (auto read =
          select(connection,
                 "select gate_run_id, gate_key, spec_path, blob, actor_kind, by_claimed, comment_count, canonical, sent_at_ms "
                 "from spec_batches where run_id = ?1 and batch_id = ?2 and conductor_run_id = ?3",
                 {run_id, id, conductor}, "read a comment batch",
                 [&](sqlite3_stmt* row) {
                   found = stored_spec_batch{.run_id_           = std::string{run_id},
                                             .conductor_run_id_ = std::string{conductor},
                                             .content_          = {.batch_id_    = std::string{id},
                                                                   .gate_run_id_ = column_text(row, 0),
                                                                   .gate_key_    = column_text(row, 1),
                                                                   .spec_path_   = column_text(row, 2),
                                                                   .blob_        = column_text(row, 3),
                                                                   .actor_kind_  = column_text(row, 4),
                                                                   .by_claimed_  = column_text(row, 5),
                                                                   .comments_    = {}},
                                             .canonical_        = column_text(row, 7),
                                             .sent_at_ms_       = sqlite3_column_int64(row, 8)};
                   count = sqlite3_column_int64(row, 6);
                 });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  if (!found) {
    return found;
  }
  if (auto read = select(connection,
                         "select comment_id, kind, line_start, line_end, quote, requirement_id, text, replacement "
                         "from spec_comments where run_id = ?1 and batch_id = ?2 order by position",
                         {run_id, id}, "read the comments of a batch",
                         [&](sqlite3_stmt* row) {
                           found->content_.comments_.push_back(spec_comment{.id_             = column_text(row, 0),
                                                                            .kind_           = column_text(row, 1),
                                                                            .first_line_     = sqlite3_column_int64(row, 2),
                                                                            .last_line_      = sqlite3_column_int64(row, 3),
                                                                            .quote_          = column_text(row, 4),
                                                                            .requirement_id_ = optional_text(row, 5),
                                                                            .text_           = column_text(row, 6),
                                                                            .replacement_    = optional_text(row, 7)});
                         });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  if (static_cast<std::int64_t>(found->content_.comments_.size()) != count || canonical(found->content_) != found->canonical_ ||
      batch_id(found->content_) != id) {
    return corrupt_spec(
        std::format("the stored batch {} is not what its writer recorded: its rows do not match its canonical form", id));
  }
  return found;
}

} // namespace

auto count_lines(std::string_view text) noexcept -> std::int64_t {
  auto lines = static_cast<std::int64_t>(std::ranges::count(text, '\n'));
  if (!text.empty() && text.back() != '\n') {
    ++lines;
  }
  return lines;
}

auto validate(spec_batch const& value) -> std::expected<void, error> {
  if (!value.batch_id_.empty() && (value.batch_id_.size() != 64 || !lower_hex(value.batch_id_))) {
    return invalid("batch id must be 64 lowercase hexadecimal digits");
  }
  if (auto problem = text_problem(value.gate_run_id_, 128, false)) {
    return invalid(std::format("gate run id {}", *problem));
  }
  if (auto problem = text_problem(value.gate_key_, 64, false)) {
    return invalid(std::format("gate key {}", *problem));
  }
  if (auto problem = path_problem(value.spec_path_)) {
    return invalid(std::format("spec path {}", *problem));
  }
  if (!blob_ok(value.blob_)) {
    return invalid("blob must be 40 or 64 lowercase hexadecimal digits");
  }
  if (value.actor_kind_ != "person" && value.actor_kind_ != "workflow") {
    return invalid("actor kind must be person or workflow");
  }
  if (auto problem = text_problem(value.by_claimed_, 128, false)) {
    return invalid(std::format("by {}", *problem));
  }
  if (value.comments_.empty() || value.comments_.size() > max_batch_comments) {
    return invalid(std::format("comments must be 1 to {}", max_batch_comments));
  }
  std::set<std::string_view> seen;
  for (auto const& [index, item] : std::views::enumerate(value.comments_)) {
    if (auto problem = comment_problem(item)) {
      return invalid(std::format("comments[{}] {}", index + 1, *problem));
    }
    if (!seen.insert(item.id_).second) {
      return invalid(std::format("comments[{}] repeats the id {}", index + 1, item.id_));
    }
  }
  if (batch_text(value, true).size() > max_batch_bytes) {
    return invalid(std::format("the batch is more than {} bytes", max_batch_bytes));
  }
  return {};
}

auto canonical_without_id(spec_batch const& value) -> std::string {
  return batch_text(value, false);
}

auto batch_id(spec_batch const& value) -> std::string {
  return engine::crypto::sha256_hex(canonical_without_id(value));
}

auto canonical(spec_batch const& value) -> std::string {
  return batch_text(value, true);
}

namespace {

/// Checks a batch for @p conductor_run_id under @p run_id before any transaction.
auto spec_batch_problem(std::string_view run_id, std::string_view conductor_run_id, spec_batch const& value)
    -> std::expected<void, error> {
  if (auto problem = run_identifier_problem(run_id)) {
    return invalid(std::format("run id {}", *problem));
  }
  if (auto problem = run_identifier_problem(conductor_run_id)) {
    return invalid(std::format("conductor run id {}", *problem));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (value.batch_id_ != batch_id(value)) {
    return invalid("the batch id is not the digest of the batch");
  }
  // The conductor is the run that opens the gate the batch answers: a batch for the gate of another run is not this
  // conductor's, and the conductor's own reads (scoped by its run id) are what bind a batch to the run that asked.
  if (value.gate_run_id_ != conductor_run_id) {
    return invalid("the gate of a batch is opened by the conductor that reads it");
  }
  return {};
}

/// Writes a batch and its comments in the caller's transaction. @p text is its canonical form.
/// @return Whether rows were written: `false` when the identical batch was already stored.
auto insert_spec_batch(sqlite3* connection, std::string_view run_id, std::string_view conductor_run_id, spec_batch const& value,
                       std::string_view text) -> std::expected<bool, error> {
  auto existing = std::optional<std::pair<std::string, std::string>>{};
  if (auto read = select(connection, "select conductor_run_id, canonical from spec_batches where run_id = ?1 and batch_id = ?2",
                         {run_id, std::string_view{value.batch_id_}}, "look for the comment batch",
                         [&](sqlite3_stmt* row) { existing = std::pair{column_text(row, 0), column_text(row, 1)}; });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  if (existing) {
    if (existing->first == conductor_run_id && existing->second == text) {
      return false;
    }
    return std::unexpected(error(error_code::record_conflict,
                                 std::format("comment batch {} of run {} is already recorded with different content or for "
                                             "another conductor",
                                             value.batch_id_, run_id)));
  }
  // A batch answers a gate the store records: the foreign key holds it, and the check names it.
  auto recorded = gate_recorded(connection, run_id, value.gate_run_id_, value.gate_key_);
  if (!recorded) {
    return std::unexpected(std::move(recorded.error()));
  }
  if (!*recorded) {
    return invalid(std::format("{} is not recorded: a batch answers a recorded gate",
                               gate_where(run_id, value.gate_run_id_, value.gate_key_)));
  }
  auto batches = std::int64_t{};
  if (auto read = select(connection, "select count(*) from spec_batches where run_id = ?1", {run_id}, "count the comment batches",
                         [&](sqlite3_stmt* row) { batches = sqlite3_column_int64(row, 0); });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  if (batches >= static_cast<std::int64_t>(max_batches_per_root)) {
    return std::unexpected(error(error_code::too_many_batches,
                                 std::format("run {} already holds {} comment batches", run_id, max_batches_per_root)));
  }

  if (auto inserted =
          execute(connection,
                  "insert into spec_batches (run_id, batch_id, conductor_run_id, gate_run_id, gate_key, spec_path, blob, "
                  "actor_kind, by_claimed, comment_count, canonical, sent_at_ms) "
                  "values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)",
                  {run_id, std::string_view{value.batch_id_}, conductor_run_id, std::string_view{value.gate_run_id_},
                   std::string_view{value.gate_key_}, std::string_view{value.spec_path_}, std::string_view{value.blob_},
                   std::string_view{value.actor_kind_}, std::string_view{value.by_claimed_},
                   static_cast<std::int64_t>(value.comments_.size()), text, now_ms()},
                  "record a comment batch");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  for (auto const& [index, item] : std::views::enumerate(value.comments_)) {
    if (auto inserted =
            execute(connection,
                    "insert into spec_comments (run_id, batch_id, position, comment_id, kind, line_start, line_end, "
                    "quote, requirement_id, text, replacement) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)",
                    {run_id, std::string_view{value.batch_id_}, static_cast<std::int64_t>(index + 1), std::string_view{item.id_},
                     std::string_view{item.kind_}, item.first_line_, item.last_line_, std::string_view{item.quote_},
                     nullable(item.requirement_id_), std::string_view{item.text_}, nullable(item.replacement_)},
                    "record a comment");
        !inserted) {
      return std::unexpected(storage(inserted.error()));
    }
  }
  return true;
}

} // namespace

auto put_spec_batch(database& target, std::string_view run_id, std::string_view conductor_run_id, spec_batch const& value)
    -> std::expected<put_batch_result, error> {
  if (auto checked = spec_batch_problem(run_id, conductor_run_id, value); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  auto const text = canonical(value);

  auto* const connection = target.native_handle();
  if (connection == nullptr) {
    return closed();
  }
  sqlite::writer_transaction transaction{connection};
  if (auto begun = transaction.begin("record a comment batch"); !begun) {
    return std::unexpected(storage(begun.error()));
  }
  auto created = insert_spec_batch(connection, run_id, conductor_run_id, value, text);
  if (!created) {
    return std::unexpected(std::move(created.error()));
  }
  if (!*created) {
    return put_batch_result{.batch_id_ = value.batch_id_, .created_ = false};
  }
  if (auto committed = transaction.commit("record a comment batch"); !committed) {
    return std::unexpected(storage(committed.error()));
  }
  return put_batch_result{.batch_id_ = value.batch_id_, .created_ = true};
}

auto put_spec_send(database& target, std::string_view run_id, std::string_view conductor_run_id, spec_batch const& batch,
                   gate_answer const& answer, action_attempt const& acted) -> std::expected<put_batch_result, error> {
  if (auto checked = spec_batch_problem(run_id, conductor_run_id, batch); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto checked = gate_answer_problem(run_id, batch.gate_run_id_, batch.gate_key_, answer); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  auto const text   = canonical(batch);
  auto const sha256 = digest(answer);

  auto* const connection = target.native_handle();
  if (connection == nullptr) {
    return closed();
  }
  sqlite::writer_transaction transaction{connection};
  if (auto begun = begin_write(transaction, "record a comment batch and its answer"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto created = insert_spec_batch(connection, run_id, conductor_run_id, batch, text);
  if (!created) {
    return std::unexpected(std::move(created.error()));
  }
  if (auto answered = insert_gate_answer(connection, run_id, batch.gate_run_id_, batch.gate_key_, answer, sha256); !answered) {
    return std::unexpected(std::move(answered.error()));
  }
  if (auto recorded = record_action(connection, run_id, "spec_batch", batch.batch_id_, acted); !recorded) {
    return std::unexpected(std::move(recorded.error()));
  }
  if (auto committed = commit_write(transaction, "record a comment batch and its answer"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_batch_result{.batch_id_ = batch.batch_id_, .created_ = *created};
}

namespace {

auto write_spec_version(database& target, std::string_view run_id, std::string_view conductor_run_id, std::int64_t revision,
                        spec_version_record const& value, std::optional<spec_answered> const& answered,
                        action_attempt const* acted) -> std::expected<put_version_result, error> {
  if (auto problem = run_identifier_problem(run_id)) {
    return invalid(std::format("run id {}", *problem));
  }
  if (auto problem = run_identifier_problem(conductor_run_id)) {
    return invalid(std::format("conductor run id {}", *problem));
  }
  if (revision < 1) {
    return invalid("revision must be 1 or more");
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  if (answered) {
    if (auto valid = validate(*answered); !valid) {
      return std::unexpected(std::move(valid.error()));
    }
  }

  auto* const connection = target.native_handle();
  if (connection == nullptr) {
    return closed();
  }
  sqlite::writer_transaction transaction{connection};
  if (auto begun = transaction.begin("record a spec version"); !begun) {
    return std::unexpected(storage(begun.error()));
  }

  auto stored = load_version(connection, run_id, conductor_run_id, revision);
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    auto const& have = **stored;
    auto const  same = have.content_.path_ == value.path_ && have.content_.blob_ == value.blob_ &&
                       have.content_.bytes_ == value.bytes_ && have.content_.line_count_ == value.line_count_ &&
                       have.content_.text_ == value.text_ &&
                       have.batch_id_ == (answered ? std::optional<std::string>{answered->batch_id_} : std::nullopt) &&
                       same_answers(have.answers_, answered ? answered->answers_ : std::vector<spec_answer>{});
    if (same) {
      if (acted == nullptr) {
        return put_version_result{.created_ = false};
      }
      // A retry of a write that committed: the version is there, and so is its record unless an older binary wrote it.
      if (auto recorded = record_action(connection, run_id, "spec_version", spec_version_record_key(conductor_run_id, revision),
                                        *acted, "recorded");
          !recorded) {
        return std::unexpected(std::move(recorded.error()));
      }
      if (auto committed = transaction.commit("record a spec version"); !committed) {
        return std::unexpected(storage(committed.error()));
      }
      return put_version_result{.created_ = false};
    }
    return std::unexpected(
        error(error_code::record_conflict,
              std::format("spec revision {} of run {} (conductor {}) is already recorded with different content", revision,
                          run_id, conductor_run_id)));
  }

  if (answered) {
    auto owner = std::optional<std::string>{};
    if (auto read = select(connection, "select conductor_run_id from spec_batches where run_id = ?1 and batch_id = ?2",
                           {run_id, std::string_view{answered->batch_id_}}, "look for the answered batch",
                           [&](sqlite3_stmt* row) { owner = column_text(row, 0); });
        !read) {
      return std::unexpected(std::move(read.error()));
    }
    if (!owner || *owner != conductor_run_id) {
      return invalid(std::format("comment batch {} is not recorded for this conductor", answered->batch_id_));
    }
    std::vector<std::string> ids;
    if (auto read =
            select(connection, "select comment_id from spec_comments where run_id = ?1 and batch_id = ?2 order by position",
                   {run_id, std::string_view{answered->batch_id_}}, "read the comments of the answered batch",
                   [&](sqlite3_stmt* row) { ids.push_back(column_text(row, 0)); });
        !read) {
      return std::unexpected(std::move(read.error()));
    }
    auto given = std::vector<std::string>{};
    for (auto const& item : answered->answers_) {
      given.push_back(item.comment_id_);
    }
    std::ranges::sort(given);
    auto expected = ids;
    std::ranges::sort(expected);
    if (given != expected) {
      return invalid(std::format("the answers must be exactly one for each of the {} comments of batch {}", ids.size(),
                                 answered->batch_id_));
    }
    auto answered_before = std::int64_t{};
    if (auto read = select(connection, "select count(*) from spec_answers where run_id = ?1 and batch_id = ?2",
                           {run_id, std::string_view{answered->batch_id_}}, "look for answers to the batch",
                           [&](sqlite3_stmt* row) { answered_before = sqlite3_column_int64(row, 0); });
        !read) {
      return std::unexpected(std::move(read.error()));
    }
    if (answered_before > 0) {
      return std::unexpected(error(error_code::record_conflict,
                                   std::format("comment batch {} is already answered by another revision", answered->batch_id_)));
    }
  }

  if (auto inserted = execute(connection,
                              "insert into spec_versions (run_id, conductor_run_id, revision, path, blob, bytes, line_count, "
                              "text, batch_id, recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
                              {run_id, conductor_run_id, revision, std::string_view{value.path_}, std::string_view{value.blob_},
                               value.bytes_, value.line_count_, std::string_view{value.text_},
                               answered ? argument{std::string_view{answered->batch_id_}} : argument{std::monostate{}}, now_ms()},
                              "record a spec version");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (answered) {
    for (auto const& item : answered->answers_) {
      if (auto inserted =
              execute(connection,
                      "insert into spec_answers (run_id, conductor_run_id, revision, batch_id, comment_id, verdict, "
                      "text) values (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
                      {run_id, conductor_run_id, revision, std::string_view{answered->batch_id_},
                       std::string_view{item.comment_id_}, std::string_view{item.verdict_}, std::string_view{item.text_}},
                      "record an answer");
          !inserted) {
        return std::unexpected(storage(inserted.error()));
      }
    }
  }
  if (acted != nullptr) {
    if (auto recorded = record_action(connection, run_id, "spec_version", spec_version_record_key(conductor_run_id, revision),
                                      *acted, "recorded");
        !recorded) {
      return std::unexpected(std::move(recorded.error()));
    }
  }
  if (auto committed = transaction.commit("record a spec version"); !committed) {
    return std::unexpected(storage(committed.error()));
  }
  return put_version_result{.created_ = true};
}

} // namespace

auto spec_version_record_key(std::string_view conductor_run_id, std::int64_t revision) -> std::string {
  return std::format("{}/{}", conductor_run_id, revision);
}

auto put_spec_version(database& target, std::string_view run_id, std::string_view conductor_run_id, std::int64_t revision,
                      spec_version_record const& value, std::optional<spec_answered> const& answered)
    -> std::expected<put_version_result, error> {
  return write_spec_version(target, run_id, conductor_run_id, revision, value, answered, nullptr);
}

auto put_spec_version(database& target, std::string_view run_id, std::string_view conductor_run_id, std::int64_t revision,
                      spec_version_record const& value, std::optional<spec_answered> const& answered, action_attempt const& acted)
    -> std::expected<put_version_result, error> {
  return write_spec_version(target, run_id, conductor_run_id, revision, value, answered, &acted);
}

auto get_spec_version(database& source, std::string_view run_id, std::optional<std::string_view> conductor_run_id,
                      std::optional<std::int64_t> revision) -> std::expected<std::optional<stored_spec_version>, error> {
  auto* const connection = source.native_handle();
  if (connection == nullptr) {
    return closed();
  }
  if (auto const present = has_table(connection, "spec_versions"); !present) {
    return std::unexpected(std::move(present.error()));
  } else if (!*present) {
    return std::optional<stored_spec_version>{};
  }
  auto conductor = std::string{conductor_run_id.value_or("")};
  if (!conductor_run_id) {
    std::vector<std::string> conductors;
    if (auto read =
            select(connection, "select distinct conductor_run_id from spec_versions where run_id = ?1 order by 1", {run_id},
                   "list the conductors of a run", [&](sqlite3_stmt* row) { conductors.push_back(column_text(row, 0)); });
        !read) {
      return std::unexpected(std::move(read.error()));
    }
    if (conductors.empty()) {
      return std::optional<stored_spec_version>{};
    }
    if (conductors.size() > 1) {
      auto list = std::string{};
      for (auto const& name : conductors) {
        list += (list.empty() ? "" : ", ") + name;
      }
      return std::unexpected(error(error_code::ambiguous_conductor, std::format("run {} has spec versions from {} conductors: {}",
                                                                                run_id, conductors.size(), list)));
    }
    conductor = conductors.front();
  }
  return load_version(connection, run_id, conductor, revision);
}

auto get_spec_batch(database& source, std::string_view run_id, std::string_view conductor_run_id, std::string_view id)
    -> std::expected<std::optional<stored_spec_batch>, error> {
  auto* const connection = source.native_handle();
  if (connection == nullptr) {
    return closed();
  }
  if (auto const present = has_table(connection, "spec_batches"); !present) {
    return std::unexpected(std::move(present.error()));
  } else if (!*present) {
    return std::optional<stored_spec_batch>{};
  }
  return load_batch(connection, run_id, conductor_run_id, id);
}

auto spec_history(database& source, std::string_view run_id) -> std::expected<spec_record, error> {
  auto* const connection = source.native_handle();
  if (connection == nullptr) {
    return closed();
  }
  spec_record record{.run_id_ = std::string{run_id}, .conductors_ = {}};
  if (auto const present = has_table(connection, "spec_versions"); !present) {
    return std::unexpected(std::move(present.error()));
  } else if (!*present) {
    return record;
  }
  std::vector<std::string> conductors;
  if (auto read =
          select(connection,
                 "select conductor_run_id from spec_versions where run_id = ?1 union "
                 "select conductor_run_id from spec_batches where run_id = ?1 order by 1",
                 {run_id}, "list the conductors of a run", [&](sqlite3_stmt* row) { conductors.push_back(column_text(row, 0)); });
      !read) {
    return std::unexpected(std::move(read.error()));
  }
  for (auto const& conductor : conductors) {
    spec_conductor_record     entry{.conductor_run_id_ = conductor, .versions_ = {}, .batches_ = {}};
    std::vector<std::int64_t> revisions;
    if (auto read =
            select(connection, "select revision from spec_versions where run_id = ?1 and conductor_run_id = ?2 order by revision",
                   {run_id, std::string_view{conductor}}, "list the spec versions",
                   [&](sqlite3_stmt* row) { revisions.push_back(sqlite3_column_int64(row, 0)); });
        !read) {
      return std::unexpected(std::move(read.error()));
    }
    for (auto const revision : revisions) {
      auto version = load_version(connection, run_id, conductor, revision);
      if (!version) {
        return std::unexpected(std::move(version.error()));
      }
      if (*version) {
        entry.versions_.push_back(std::move(**version));
      }
    }
    std::vector<std::string> ids;
    if (auto read = select(connection,
                           "select batch_id from spec_batches where run_id = ?1 and conductor_run_id = ?2 "
                           "order by sent_at_ms, batch_id",
                           {run_id, std::string_view{conductor}}, "list the comment batches",
                           [&](sqlite3_stmt* row) { ids.push_back(column_text(row, 0)); });
        !read) {
      return std::unexpected(std::move(read.error()));
    }
    for (auto const& id : ids) {
      auto batch = load_batch(connection, run_id, conductor, id);
      if (!batch) {
        return std::unexpected(std::move(batch.error()));
      }
      if (*batch) {
        entry.batches_.push_back(std::move(**batch));
      }
    }
    record.conductors_.push_back(std::move(entry));
  }
  return record;
}

// ---------------------------------------------------------------------------
// Actors and action grants

namespace {

constexpr auto max_bundle_bytes = std::size_t{128};

constexpr auto actor_columns = std::string_view{"actor_id, kind, name, principal, bundle, created_at_ms, acts_for"};
// The columns of a store from before migration 0020, which a reader reads as it is.
constexpr auto old_actor_columns = std::string_view{"actor_id, kind, name, principal, bundle, created_at_ms, null"};

auto actor_of(sqlite3_stmt* row) -> std::expected<actor, error> {
  auto kind = parse_actor_kind(column_text(row, 1));
  if (!kind) {
    return std::unexpected(error(error_code::storage, "a stored actor has an unknown kind"));
  }
  return actor{.actor_id_      = column_text(row, 0),
               .kind_          = *kind,
               .name_          = column_text(row, 2),
               .principal_     = optional_text(row, 3),
               .bundle_        = optional_text(row, 4),
               .created_at_ms_ = sqlite3_column_int64(row, 5),
               .grants_        = {},
               .acts_for_      = optional_text(row, 6)};
}

/// Fills each actor's grants, in the order of `actions`.
auto with_grants(sqlite3* connection, std::vector<actor> found) -> std::expected<std::vector<actor>, error> {
  for (auto& each : found) {
    auto held = std::vector<std::string>{};
    if (auto read = select(connection, "select action from action_grants where actor_id = ?1", {std::string_view{each.actor_id_}},
                           "read an actor's grants", [&](sqlite3_stmt* row) { held.push_back(column_text(row, 0)); });
        !read) {
      return std::unexpected(std::move(read.error()));
    }
    for (auto const action : actions) {
      if (std::ranges::contains(held, action)) {
        each.grants_.emplace_back(action);
      }
    }
  }
  return found;
}

/// The actors @p sql selects (it names `actor_columns`), with their grants; none when the tables do not exist yet.
auto actors_where(database& source, std::string sql, std::initializer_list<argument> arguments, std::string_view context)
    -> std::expected<std::vector<actor>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto const absent = table_missing(*connection, "actors");
  if (!absent) {
    return std::unexpected(absent.error());
  }
  if (!*absent) {
    auto const delegation = has_column(*connection, "actors", "acts_for");
    if (!delegation) {
      return std::unexpected(delegation.error());
    }
    if (!*delegation) {
      sql.replace(sql.find(actor_columns), actor_columns.size(), old_actor_columns);
    }
  }
  auto rows = query_rows_in<actor>(*connection, "actors", sql, arguments, context, actor_of);
  if (!rows) {
    return std::unexpected(std::move(rows.error()));
  }
  return with_grants(*connection, std::move(*rows));
}

auto one_actor(std::expected<std::vector<actor>, error> rows) -> std::expected<std::optional<actor>, error> {
  return first_of(std::move(rows));
}

/// Checks a list of actions: at least one, each one of `actions`.
auto check_actions(std::span<std::string const> named) -> std::expected<void, error> {
  if (named.empty()) {
    return invalid("name at least one action");
  }
  for (auto const& each : named) {
    if (!valid_action(each)) {
      return invalid(std::format(
          "unknown action {:?}: the actions are comment, ready, begin, gate.answer, question.answer, steer, manage and publish",
          each.substr(0, 64)));
    }
  }
  return {};
}

auto actor_exists(sqlite3* connection, std::string_view actor_id) -> std::expected<bool, error> {
  auto found = find_digest(connection, "select actor_id from actors where actor_id = ?1", {actor_id}, "look for the actor");
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  return found->has_value();
}

auto uuid_source() -> engine::crypto::uuid_v7_source& {
  static engine::crypto::uuid_v7_source source;
  return source;
}

} // namespace

auto valid_action(std::string_view action) -> bool {
  return std::ranges::contains(actions, action);
}

auto to_string(actor_kind kind) -> std::string_view {
  return kind == actor_kind::person ? "person" : "workflow";
}

auto parse_actor_kind(std::string_view name) -> std::optional<actor_kind> {
  if (name == "person") {
    return actor_kind::person;
  }
  if (name == "workflow") {
    return actor_kind::workflow;
  }
  return std::nullopt;
}

auto actor::holds(std::string_view action) const -> bool {
  return std::ranges::contains(grants_, action);
}

auto validate_actor_name(std::string_view name) -> std::expected<void, error> {
  if (auto problem = name_problem(name)) {
    return invalid(std::format("actor name {}", *problem));
  }
  return {};
}

auto add_actor(database& target, actor_kind kind, std::string_view name, std::string_view mapped_from,
               std::optional<std::string_view> acts_for) -> std::expected<std::pair<actor, bool>, error> {
  if (auto valid = validate_actor_name(name); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const person = kind == actor_kind::person;
  if (auto problem = person ? name_problem(mapped_from) : token_problem(mapped_from, max_bundle_bytes)) {
    return invalid(std::format("{} {}", person ? "principal" : "bundle", *problem));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  if (acts_for && (!person || *acts_for == mapped_from)) {
    return invalid("only a person is delegated, and to another person's principal");
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "add an actor"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  if (acts_for) {
    auto own =
        find_digest(*connection, "select actor_id from actors where kind = 'person' and principal = ?1 and acts_for is null",
                    {*acts_for}, "look for the person delegated from");
    if (!own) {
      return std::unexpected(std::move(own.error()));
    }
    if (!*own) {
      return invalid(std::format("no person who is not delegated maps from the principal {:?}", acts_for->substr(0, 64)));
    }
  }
  auto const delegated = acts_for ? std::optional<std::string>{*acts_for} : std::nullopt;
  auto const column    = person ? std::string_view{"principal"} : std::string_view{"bundle"};
  auto       taken     = query_rows<actor>(
      *connection, std::format("select {} from actors where (kind = ?1 and name = ?2) or {} = ?3", actor_columns, column),
      {to_string(kind), name, mapped_from}, "look for the actor", actor_of);
  if (!taken) {
    return std::unexpected(std::move(taken.error()));
  }
  if (!taken->empty()) {
    auto const& found = taken->front();
    auto const  same  = taken->size() == 1 && found.kind_ == kind && found.name_ == name &&
                        (person ? found.principal_ : found.bundle_) == std::optional<std::string>{mapped_from} &&
                        found.acts_for_ == delegated;
    if (!same) {
      return std::unexpected(
          error(error_code::record_conflict, std::format("the {} name {:?} or the {} {:?} already belongs to another actor",
                                                         to_string(kind), name, column, mapped_from)));
    }
    auto loaded = with_grants(*connection, std::move(*taken));
    if (!loaded) {
      return std::unexpected(std::move(loaded.error()));
    }
    return std::pair{std::move(loaded->front()), false};
  }
  auto added = actor{.actor_id_      = uuid_source()(),
                     .kind_          = kind,
                     .name_          = std::string{name},
                     .principal_     = person ? std::optional<std::string>{mapped_from} : std::nullopt,
                     .bundle_        = person ? std::nullopt : std::optional<std::string>{mapped_from},
                     .created_at_ms_ = now_ms(),
                     .grants_        = {},
                     .acts_for_      = delegated};
  if (auto inserted = execute(*connection,
                              "insert into actors (actor_id, kind, name, principal, bundle, created_at_ms, acts_for) values "
                              "(?1, ?2, ?3, ?4, ?5, ?6, ?7)",
                              {std::string_view{added.actor_id_}, to_string(kind), name, nullable(added.principal_),
                               nullable(added.bundle_), added.created_at_ms_, nullable(added.acts_for_)},
                              "add an actor");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "add an actor"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return std::pair{std::move(added), true};
}

auto list_actors(database& source) -> std::expected<std::vector<actor>, error> {
  return actors_where(
      source, std::format("select {} from actors order by case kind when 'person' then 0 else 1 end, name", actor_columns), {},
      "list the actors");
}

auto find_actor(database& source, actor_kind kind, std::string_view name) -> std::expected<std::optional<actor>, error> {
  return one_actor(actors_where(source, std::format("select {} from actors where kind = ?1 and name = ?2", actor_columns),
                                {to_string(kind), name}, "find an actor"));
}

auto actor_for_principal(database& source, std::string_view principal) -> std::expected<std::optional<actor>, error> {
  return one_actor(actors_where(source,
                                std::format("select {} from actors where kind = 'person' and principal = ?1", actor_columns),
                                {principal}, "find the principal's actor"));
}

auto actor_for_bundle(database& source, std::string_view bundle) -> std::expected<std::optional<actor>, error> {
  return one_actor(actors_where(source,
                                std::format("select {} from actors where kind = 'workflow' and bundle = ?1", actor_columns),
                                {bundle}, "find the bundle's actor"));
}

auto authorize_person(database& source, std::string_view principal, std::string_view action) -> std::expected<actor, error> {
  if (!valid_action(action)) {
    return invalid(std::format("unknown action {:?}", action.substr(0, 64)));
  }
  auto found = actor_for_principal(source, principal);
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    return std::unexpected(
        error(error_code::actor_not_found, std::format("no actor maps from the principal {:?}", principal.substr(0, 64))));
  }
  if (!(*found)->holds(action)) {
    return std::unexpected(
        error(error_code::not_granted, std::format("the person {} does not hold the action {}", (*found)->name_, action)));
  }
  return std::move(**found);
}

auto grant_actions(database& target, std::string_view actor_id, std::span<std::string const> granted,
                   std::string_view by_actor_id) -> std::expected<std::vector<std::string>, error> {
  if (auto checked = check_actions(granted); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "grant actions"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  for (auto const id : {actor_id, by_actor_id}) {
    auto exists = actor_exists(*connection, id);
    if (!exists) {
      return std::unexpected(std::move(exists.error()));
    }
    if (!*exists) {
      return std::unexpected(error(error_code::actor_not_found, std::format("no actor {:?}", id.substr(0, 64))));
    }
  }
  // A delegated actor answers questions and nothing that gives authority.
  if (std::ranges::any_of(granted, [](std::string const& each) { return each != "question.answer"; })) {
    auto delegated = find_digest(*connection, "select acts_for from actors where actor_id = ?1 and acts_for is not null",
                                 {actor_id}, "look for the actor's delegation");
    if (!delegated) {
      return std::unexpected(std::move(delegated.error()));
    }
    if (*delegated) {
      return invalid("a delegated actor may hold question.answer only");
    }
  }
  // Publishing leaves the machine, so only a person may hold the grant that approves it.
  if (std::ranges::contains(granted, std::string{"publish"})) {
    auto kind = find_digest(*connection, "select kind from actors where actor_id = ?1", {actor_id}, "look for the actor's kind");
    if (!kind) {
      return std::unexpected(std::move(kind.error()));
    }
    if (kind->value_or("") != "person") {
      return invalid("publish is held by a person only; a workflow is never granted it");
    }
  }
  auto       added = std::vector<std::string>{};
  auto const at    = now_ms();
  for (auto const action : actions) {
    if (!std::ranges::contains(granted, action)) {
      continue;
    }
    auto held = find_digest(*connection, "select action from action_grants where actor_id = ?1 and action = ?2",
                            {actor_id, action}, "look for the grant");
    if (!held) {
      return std::unexpected(std::move(held.error()));
    }
    if (*held) {
      continue;
    }
    if (auto inserted =
            execute(*connection,
                    "insert into action_grants (actor_id, action, granted_at_ms, granted_by_actor_id) values (?1, ?2, "
                    "?3, ?4)",
                    {actor_id, action, at, by_actor_id}, "grant an action");
        !inserted) {
      return std::unexpected(storage(inserted.error()));
    }
    added.emplace_back(action);
  }
  if (auto committed = commit_write(transaction, "grant actions"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return added;
}

auto revoke_actions(database& target, std::string_view actor_id, std::span<std::string const> revoked)
    -> std::expected<std::vector<std::string>, error> {
  if (auto checked = check_actions(revoked); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "revoke actions"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto exists = actor_exists(*connection, actor_id);
  if (!exists) {
    return std::unexpected(std::move(exists.error()));
  }
  if (!*exists) {
    return std::unexpected(error(error_code::actor_not_found, std::format("no actor {:?}", actor_id.substr(0, 64))));
  }
  auto removed = std::vector<std::string>{};
  for (auto const action : actions) {
    if (!std::ranges::contains(revoked, action)) {
      continue;
    }
    auto held = find_digest(*connection, "select action from action_grants where actor_id = ?1 and action = ?2",
                            {actor_id, action}, "look for the grant");
    if (!held) {
      return std::unexpected(std::move(held.error()));
    }
    if (!*held) {
      continue;
    }
    if (action == "manage") {
      auto others = find_digest(*connection,
                                "select g.actor_id from action_grants as g join actors as a on a.actor_id = g.actor_id "
                                "where g.action = 'manage' and a.kind = 'person' and g.actor_id <> ?1 limit 1",
                                {actor_id}, "look for another manager");
      if (!others) {
        return std::unexpected(std::move(others.error()));
      }
      if (!*others) {
        return invalid("the last person who holds manage keeps it: grant manage to another person first");
      }
    }
    if (auto deleted = execute(*connection, "delete from action_grants where actor_id = ?1 and action = ?2", {actor_id, action},
                               "revoke an action");
        !deleted) {
      return std::unexpected(storage(deleted.error()));
    }
    removed.emplace_back(action);
  }
  if (auto committed = commit_write(transaction, "revoke actions"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return removed;
}

// ---------------------------------------------------------------------------
// Action records

namespace {

constexpr auto action_record_columns =
    std::string_view{"run_id, record, record_key, actor_id, action, principal, request_key, state, error, acted_at_ms"};

auto parse_action_state(std::string_view name) -> std::optional<action_state> {
  for (auto const state : {action_state::pending, action_state::delivered, action_state::failed, action_state::recorded}) {
    if (to_string(state) == name) {
      return state;
    }
  }
  return std::nullopt;
}

auto action_record_of(sqlite3_stmt* row) -> std::expected<action_record, error> {
  auto state = parse_action_state(column_text(row, 7));
  if (!state) {
    return std::unexpected(error(error_code::storage, "a stored action record has an unknown state"));
  }
  return action_record{.run_id_      = column_text(row, 0),
                       .record_      = column_text(row, 1),
                       .record_key_  = column_text(row, 2),
                       .actor_id_    = column_text(row, 3),
                       .action_      = column_text(row, 4),
                       .principal_   = optional_text(row, 5),
                       .request_key_ = optional_text(row, 6),
                       .state_       = *state,
                       .error_       = optional_text(row, 8),
                       .acted_at_ms_ = sqlite3_column_int64(row, 9)};
}

auto valid_record(std::string_view record) -> bool {
  return std::ranges::contains(action_records, record);
}

} // namespace

auto to_string(action_state state) -> std::string_view {
  switch (state) {
  case action_state::pending:
    return "pending";
  case action_state::delivered:
    return "delivered";
  case action_state::failed:
    return "failed";
  case action_state::recorded:
    return "recorded";
  }
  return "pending";
}

auto gate_answer_record_key(std::string_view gate_run_id, std::string_view gate_key, std::string_view answer_id) -> std::string {
  return std::format("{}/{}/{}", gate_run_id, gate_key, answer_id);
}

auto set_action_state(database& target, std::string_view run_id, std::string_view record, std::string_view record_key,
                      action_state state, std::optional<std::string_view> failure) -> std::expected<void, error> {
  if (!valid_record(record)) {
    return invalid(std::format("unknown record {:?}", record.substr(0, 64)));
  }
  if ((state == action_state::failed) != failure.has_value()) {
    return invalid("a failed action record names the engine's code, and only a failed one");
  }
  if (failure) {
    if (auto problem = token_problem(*failure, 64)) {
      return invalid(std::format("error {}", *problem));
    }
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "set an action record's state"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto found = find_digest(*connection, "select state from action_records where run_id = ?1 and record = ?2 and record_key = ?3",
                           {run_id, record, record_key}, "look for the action record");
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  if (!*found) {
    return invalid(std::format("no action record of {} {} in run {}", record, record_key, run_id));
  }
  auto const failure_argument = failure ? argument{*failure} : argument{std::monostate{}};
  if (auto updated = execute(*connection,
                             "update action_records set state = ?4, error = ?5 where run_id = ?1 and record = ?2 and "
                             "record_key = ?3",
                             {run_id, record, record_key, to_string(state), failure_argument}, "set an action record's state");
      !updated) {
    return std::unexpected(storage(updated.error()));
  }
  if (auto committed = commit_write(transaction, "set an action record's state"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return {};
}

auto get_action_record(database& source, std::string_view run_id, std::string_view record, std::string_view record_key)
    -> std::expected<std::optional<action_record>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<action_record>(
      *connection, "action_records",
      std::format("select {} from action_records where run_id = ?1 and record = ?2 and record_key = ?3", action_record_columns),
      {run_id, record, record_key}, "read an action record", action_record_of));
}

auto find_action_by_request(database& source, std::string_view principal, std::string_view record, std::string_view request_key)
    -> std::expected<std::optional<action_record>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<action_record>(
      *connection, "action_records",
      std::format("select {} from action_records where principal = ?1 and record = ?2 and request_key = ?3 order by "
                  "acted_at_ms limit 1",
                  action_record_columns),
      {principal, record, request_key}, "find a request's action record", action_record_of));
}

auto find_action_by_actor_request(database& source, std::string_view actor_id, std::string_view record,
                                  std::string_view request_key) -> std::expected<std::optional<action_record>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<action_record>(
      *connection, "action_records",
      std::format("select {} from action_records where actor_id = ?1 and record = ?2 and request_key = ?3 order by "
                  "acted_at_ms limit 1",
                  action_record_columns),
      {actor_id, record, request_key}, "find an actor's request's action record", action_record_of));
}

// ---------------------------------------------------------------------------
// Ready verdicts

namespace {

auto ready_problem(std::string_view run_id, spec_ready_verdict const& value) -> std::optional<std::string> {
  if (auto problem = run_identifier_problem(run_id)) {
    return std::format("run id {}", *problem);
  }
  if (auto problem = run_identifier_problem(value.conductor_run_id_)) {
    return std::format("conductor run id {}", *problem);
  }
  if (auto problem = token_problem(value.verdict_id_, max_identifier_bytes)) {
    return std::format("verdict id {}", *problem);
  }
  if (value.revision_ < 1) {
    return "revision must be 1 or more";
  }
  if ((value.blob_.size() != 40 && value.blob_.size() != 64) || !lower_hex(value.blob_)) {
    return "blob must be 40 or 64 lowercase hexadecimal digits";
  }
  return std::nullopt;
}

auto stored_ready_of(sqlite3_stmt* row) -> std::expected<stored_spec_ready, error> {
  auto kind = parse_actor_kind(column_text(row, 7));
  if (!kind) {
    return std::unexpected(error(error_code::storage, "a ready verdict names an actor of an unknown kind"));
  }
  auto state = std::optional<action_state>{};
  if (!is_null(row, 9)) {
    state = parse_action_state(column_text(row, 9));
    if (!state) {
      return std::unexpected(error(error_code::storage, "a ready verdict's action record has an unknown state"));
    }
  }
  return stored_spec_ready{.run_id_         = column_text(row, 0),
                           .content_        = spec_ready_verdict{.verdict_id_       = column_text(row, 1),
                                                                 .conductor_run_id_ = column_text(row, 2),
                                                                 .revision_         = sqlite3_column_int64(row, 3),
                                                                 .blob_             = column_text(row, 4)},
                           .actor_id_       = column_text(row, 5),
                           .actor_name_     = column_text(row, 6),
                           .actor_kind_     = *kind,
                           .recorded_at_ms_ = sqlite3_column_int64(row, 8),
                           .state_          = state,
                           .error_          = optional_text(row, 10)};
}

constexpr auto ready_select = std::string_view{
    "select r.run_id, r.verdict_id, r.conductor_run_id, r.revision, r.blob, r.actor_id, a.name, a.kind, r.recorded_at_ms, "
    "x.state, x.error from spec_ready r join actors a on a.actor_id = r.actor_id left join action_records x on x.run_id = "
    "r.run_id and x.record = 'spec_ready' and x.record_key = r.verdict_id"};

} // namespace

auto put_spec_ready(database& target, std::string_view run_id, spec_ready_verdict const& value, action_attempt const& acted,
                    action_state initial) -> std::expected<put_ready_result, error> {
  if (auto problem = ready_problem(run_id, value)) {
    return invalid(*problem);
  }
  if (initial != action_state::pending && initial != action_state::recorded) {
    return invalid("a ready verdict is written pending, or recorded when it reaches no run");
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a ready verdict"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  // The verdict names a version the conductor recorded.
  auto version =
      find_digest(*connection, "select blob from spec_versions where run_id = ?1 and conductor_run_id = ?2 and revision = ?3",
                  {run_id, std::string_view{value.conductor_run_id_}, value.revision_}, "look for the version");
  if (!version) {
    return std::unexpected(std::move(version.error()));
  }
  if (!*version || **version != value.blob_) {
    return invalid(std::format("spec revision {} of conductor {} with blob {} is not recorded under run {}", value.revision_,
                               value.conductor_run_id_, value.blob_, run_id));
  }
  struct found {
    std::string  conductor_;
    std::int64_t revision_{};
    std::string  blob_;
    std::string  actor_id_;
  };
  auto existing = query_rows<found>(
      *connection, "select conductor_run_id, revision, blob, actor_id from spec_ready where run_id = ?1 and verdict_id = ?2",
      {run_id, std::string_view{value.verdict_id_}}, "look for the ready verdict",
      [](sqlite3_stmt* row) -> std::expected<found, error> {
        return found{column_text(row, 0), sqlite3_column_int64(row, 1), column_text(row, 2), column_text(row, 3)};
      });
  if (!existing) {
    return std::unexpected(std::move(existing.error()));
  }
  auto created = existing->empty();
  if (!created) {
    auto const& have = existing->front();
    if (have.conductor_ != value.conductor_run_id_ || have.revision_ != value.revision_ || have.blob_ != value.blob_ ||
        have.actor_id_ != acted.actor_id_) {
      return conflict(std::format("ready verdict {}", value.verdict_id_), std::format("run {}", run_id));
    }
  } else if (auto inserted =
                 execute(*connection,
                         "insert into spec_ready (run_id, verdict_id, conductor_run_id, revision, blob, actor_id, "
                         "recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
                         {run_id, std::string_view{value.verdict_id_}, std::string_view{value.conductor_run_id_}, value.revision_,
                          std::string_view{value.blob_}, std::string_view{acted.actor_id_}, now_ms()},
                         "record a ready verdict");
             !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto recorded = record_action(*connection, run_id, "spec_ready", value.verdict_id_, acted, to_string(initial)); !recorded) {
    return std::unexpected(std::move(recorded.error()));
  }
  if (auto committed = commit_write(transaction, "record a ready verdict"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_ready_result{.created_ = created};
}

auto list_spec_ready(database& source, std::string_view run_id) -> std::expected<std::vector<stored_spec_ready>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return query_rows_in<stored_spec_ready>(
      *connection, "spec_ready", std::format("{} where r.run_id = ?1 order by r.recorded_at_ms, r.verdict_id", ready_select),
      {run_id}, "read the ready verdicts", stored_ready_of);
}

auto ready_for_version(database& source, std::string_view run_id, std::string_view conductor_run_id, std::string_view blob)
    -> std::expected<std::optional<stored_spec_ready>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<stored_spec_ready>(
      *connection, "spec_ready",
      std::format("{} where r.run_id = ?1 and r.conductor_run_id = ?2 and r.blob = ?3 and x.state = 'delivered' order by "
                  "r.recorded_at_ms, r.verdict_id limit 1",
                  ready_select),
      {run_id, conductor_run_id, blob}, "look for a delivered ready verdict", stored_ready_of));
}

// ---------------------------------------------------------------------------
// Eval records

namespace {

constexpr auto eval_verdicts =
    std::array{std::string_view{"pass"}, std::string_view{"fail"}, std::string_view{"error"}, std::string_view{"skipped"}};
constexpr auto eval_modes = std::array{std::string_view{"replay"}, std::string_view{"live"}};

auto unit_interval(double value) -> bool {
  return std::isfinite(value) && value >= 0.0 && value <= 1.0;
}

auto digest_text_problem(std::string_view text) -> bool {
  return text.size() != 64 || !std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

auto write_eval_scores(json::writer& out, std::vector<eval_score> const& scores) -> void {
  out.begin_array();
  for (auto const& score : scores) {
    out.begin_object().key("name").value(std::string_view{score.name_}).key("kind").value(std::string_view{score.kind_});
    if (score.passed_) {
      out.key("passed").value(*score.passed_);
    }
    if (score.score_) {
      out.key("score").value(*score.score_);
    }
    if (score.threshold_) {
      out.key("threshold").value(*score.threshold_);
    }
    out.key("met").value(score.met_);
    if (score.note_) {
      out.key("note").value(std::string_view{*score.note_});
    }
    out.end_object();
  }
  out.end_array();
}

auto eval_scores_text(std::vector<eval_score> const& scores) -> std::string {
  json::writer out;
  write_eval_scores(out, scores);
  return text_of(out);
}

auto eval_scores_of(std::string_view text) -> std::expected<std::vector<eval_score>, error> {
  auto const bad      = [] { return std::unexpected(error(error_code::storage, "a stored score list is malformed")); };
  auto const document = json::document::parse(text);
  auto const list     = document ? document->root().get_array() : std::unexpected(document.error());
  if (!list) {
    return bad();
  }
  auto scores = std::vector<eval_score>{};
  for (auto const item : *list) {
    auto const name = item.at_key("name").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto const kind = item.at_key("kind").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto const met  = item.at_key("met").and_then([](json::value const& v) { return v.get<bool>(); });
    if (!name || !kind || !met) {
      return bad();
    }
    auto score = eval_score{.name_ = *name, .kind_ = *kind, .met_ = *met};
    if (auto passed = item.at_key("passed").and_then([](json::value const& v) { return v.get<bool>(); })) {
      score.passed_ = *passed;
    }
    if (auto number = item.at_key("score").and_then([](json::value const& v) { return v.get<double>(); })) {
      score.score_ = *number;
    }
    if (auto number = item.at_key("threshold").and_then([](json::value const& v) { return v.get<double>(); })) {
      score.threshold_ = *number;
    }
    if (auto note = item.at_key("note").and_then([](json::value const& v) { return v.get<std::string>(); })) {
      score.note_ = *note;
    }
    scores.push_back(std::move(score));
  }
  return scores;
}

auto string_map_text(std::map<std::string, std::string, std::less<>> const& map) -> std::string {
  json::writer out;
  out.begin_object();
  for (auto const& [key, value] : map) {
    out.key(key).value(std::string_view{value});
  }
  out.end_object();
  return text_of(out);
}

auto string_map_of(std::string_view text) -> std::expected<std::map<std::string, std::string, std::less<>>, error> {
  auto const document = json::document::parse(text);
  auto const object   = document ? document->root().get_object() : std::unexpected(document.error());
  if (!object) {
    return std::unexpected(error(error_code::storage, "a stored map is malformed"));
  }
  auto map = std::map<std::string, std::string, std::less<>>{};
  for (auto const member : *object) {
    auto value = member.value_.get<std::string>();
    if (!value) {
      return std::unexpected(error(error_code::storage, "a stored map holds a non-string"));
    }
    map.emplace(std::string{member.key_}, std::move(*value));
  }
  return map;
}

auto optional_real(std::optional<double> const& value) -> argument {
  return value ? argument{*value} : argument{std::monostate{}};
}

constexpr auto eval_case_columns =
    std::string_view{"run_id, writer_run_id, position, name, verdict, scores_json, note, sha256, recorded_at_ms, case_run_id"};

auto stored_eval_case_of(sqlite3_stmt* row) -> std::expected<stored_eval_case, error> {
  auto scores = eval_scores_of(column_text(row, 5));
  if (!scores) {
    return std::unexpected(std::move(scores.error()));
  }
  return stored_eval_case{
      .run_id_         = column_text(row, 0),
      .writer_run_id_  = column_text(row, 1),
      .position_       = sqlite3_column_int64(row, 2),
      .sha256_         = column_text(row, 7),
      .recorded_at_ms_ = sqlite3_column_int64(row, 8),
      .content_ = eval_case{.name_        = column_text(row, 3),
                            .verdict_     = column_text(row, 4),
                            .scores_      = std::move(*scores),
                            .note_        = is_null(row, 6) ? std::nullopt : std::optional<std::string>{column_text(row, 6)},
                            .case_run_id_ = is_null(row, 9) ? std::nullopt : std::optional<std::string>{column_text(row, 9)}}};
}

constexpr auto eval_summary_columns = std::string_view{
    "run_id, writer_run_id, mode, models_json, spent_usd, ceiling_usd, cases, passed, failed, errors, skipped, eval_sha256, "
    "case_files_json, recordings_sha256, sha256, recorded_at_ms"};

auto stored_eval_summary_of(sqlite3_stmt* row) -> std::expected<stored_eval_summary, error> {
  auto models = string_map_of(column_text(row, 3));
  auto files  = string_map_of(column_text(row, 12));
  if (!models) {
    return std::unexpected(std::move(models.error()));
  }
  if (!files) {
    return std::unexpected(std::move(files.error()));
  }
  return stored_eval_summary{
      .run_id_         = column_text(row, 0),
      .writer_run_id_  = column_text(row, 1),
      .sha256_         = column_text(row, 14),
      .recorded_at_ms_ = sqlite3_column_int64(row, 15),
      .content_ =
          eval_summary{.mode_        = column_text(row, 2),
                       .models_      = std::move(*models),
                       .spent_usd_   = sqlite3_column_double(row, 4),
                       .ceiling_usd_ = is_null(row, 5) ? std::nullopt : std::optional<double>{sqlite3_column_double(row, 5)},
                       .cases_       = sqlite3_column_int64(row, 6),
                       .passed_      = sqlite3_column_int64(row, 7),
                       .failed_      = sqlite3_column_int64(row, 8),
                       .errors_      = sqlite3_column_int64(row, 9),
                       .skipped_     = sqlite3_column_int64(row, 10),
                       .eval_sha256_ = column_text(row, 11),
                       .case_files_  = std::move(*files),
                       .recordings_sha256_ = is_null(row, 13) ? std::nullopt : std::optional<std::string>{column_text(row, 13)}}};
}

} // namespace

auto validate(eval_case const& value) -> std::expected<void, error> {
  if (auto problem = token_problem(value.name_, 128)) {
    return invalid(std::format("name {}", *problem));
  }
  if (std::ranges::find(eval_verdicts, value.verdict_) == eval_verdicts.end()) {
    return invalid("verdict must be pass, fail, error or skipped");
  }
  if (value.note_) {
    if (auto problem = text_problem(*value.note_, max_eval_note_bytes, true)) {
      return invalid(std::format("note {}", *problem));
    }
  }
  if (value.case_run_id_) {
    if (auto problem = token_problem(*value.case_run_id_, max_identifier_bytes)) {
      return invalid(std::format("case_run_id {}", *problem));
    }
  }
  if (value.scores_.size() > max_eval_scores) {
    return invalid(std::format("a case records at most {} scores", max_eval_scores));
  }
  auto met = true;
  for (auto const& [index, score] : std::views::enumerate(value.scores_)) {
    auto const where = std::format("scores[{}]", index + 1);
    if (auto problem = token_problem(score.name_, 64)) {
      return invalid(std::format("{} name {}", where, *problem));
    }
    if (score.kind_ == "pass") {
      if (!score.passed_ || score.score_ || score.threshold_ || score.met_ != *score.passed_) {
        return invalid(std::format("{} is a pass: it holds passed, and met is passed", where));
      }
    } else if (score.kind_ == "score") {
      if (score.passed_ || !score.score_ || !unit_interval(*score.score_) ||
          (score.threshold_ && !unit_interval(*score.threshold_)) ||
          score.met_ != (!score.threshold_ || *score.score_ >= *score.threshold_)) {
        return invalid(std::format("{} is a score: 0 to 1, and met is the score against its threshold", where));
      }
    } else {
      return invalid(std::format("{} kind must be pass or score", where));
    }
    if (score.note_) {
      if (auto problem = text_problem(*score.note_, max_eval_note_bytes, true)) {
        return invalid(std::format("{} note {}", where, *problem));
      }
    }
    met = met && score.met_;
  }
  // The verdicts the checks and scorers decide are checked here: a pass holds every check and meets every score's threshold,
  // a fail leaves one unmet.
  if (value.verdict_ == "pass" && !met) {
    return invalid("a case that passes holds every check and meets every score's threshold");
  }
  if (value.verdict_ == "fail" && met) {
    return invalid("a case that fails leaves a check unheld or a score under its threshold");
  }
  if ((value.verdict_ == "skipped") && !value.scores_.empty()) {
    return invalid("a skipped case has no scores");
  }
  return {};
}

auto validate(eval_summary const& value) -> std::expected<void, error> {
  if (std::ranges::find(eval_modes, value.mode_) == eval_modes.end()) {
    return invalid("mode must be replay or live");
  }
  if (value.models_.size() > 3) {
    return invalid("models names at most three vendors");
  }
  for (auto const& [vendor, model] : value.models_) {
    if (std::ranges::find(turn_vendors, vendor) == turn_vendors.end()) {
      return invalid("models names a vendor that is not anthropic, claude or codex");
    }
    if (auto problem = token_problem(model, 128)) {
      return invalid(std::format("models {} {}", vendor, *problem));
    }
  }
  if (!std::isfinite(value.spent_usd_) || value.spent_usd_ < 0) {
    return invalid("spent must be a number of dollars, not negative");
  }
  if (value.ceiling_usd_ && (!std::isfinite(*value.ceiling_usd_) || *value.ceiling_usd_ < 0)) {
    return invalid("ceiling must be a number of dollars, not negative");
  }
  auto const counts = std::array{value.cases_, value.passed_, value.failed_, value.errors_, value.skipped_};
  for (auto const count : counts) {
    if (count < 0 || count > static_cast<std::int64_t>(max_eval_cases)) {
      return invalid(std::format("a count must be 0 to {}", max_eval_cases));
    }
  }
  if (value.passed_ + value.failed_ + value.errors_ + value.skipped_ != value.cases_) {
    return invalid("the counts of each verdict must add up to the cases");
  }
  if (digest_text_problem(value.eval_sha256_)) {
    return invalid("eval_sha256 must be a SHA-256 in lowercase hexadecimal");
  }
  if (value.recordings_sha256_ && digest_text_problem(*value.recordings_sha256_)) {
    return invalid("recordings_sha256 must be a SHA-256 in lowercase hexadecimal");
  }
  if (value.case_files_.size() > max_eval_cases) {
    return invalid(std::format("case_files names at most {} files", max_eval_cases));
  }
  for (auto const& [file, sha] : value.case_files_) {
    if (auto problem = token_problem(file, 256)) {
      return invalid(std::format("a case file name {}", *problem));
    }
    if (digest_text_problem(sha)) {
      return invalid("a case file's digest must be a SHA-256 in lowercase hexadecimal");
    }
  }
  return {};
}

auto canonical(eval_case const& value) -> std::string {
  json::writer out;
  out.begin_object().key("name").value(std::string_view{value.name_}).key("verdict").value(std::string_view{value.verdict_});
  out.key("scores");
  write_eval_scores(out, value.scores_);
  if (value.note_) {
    out.key("note").value(std::string_view{*value.note_});
  }
  if (value.case_run_id_) {
    out.key("case_run_id").value(std::string_view{*value.case_run_id_});
  }
  out.end_object();
  return text_of(out);
}

auto digest(eval_case const& value) -> std::string {
  return digest_of(canonical(value));
}

auto canonical(eval_summary const& value) -> std::string {
  json::writer out;
  out.begin_object().key("mode").value(std::string_view{value.mode_}).key("models").begin_object();
  for (auto const& [vendor, model] : value.models_) {
    out.key(vendor).value(std::string_view{model});
  }
  out.end_object().key("spent_usd").value(value.spent_usd_);
  if (value.ceiling_usd_) {
    out.key("ceiling_usd").value(*value.ceiling_usd_);
  }
  out.key("cases")
      .value(value.cases_)
      .key("passed")
      .value(value.passed_)
      .key("failed")
      .value(value.failed_)
      .key("errors")
      .value(value.errors_)
      .key("skipped")
      .value(value.skipped_)
      .key("eval_sha256")
      .value(std::string_view{value.eval_sha256_})
      .key("case_files")
      .begin_object();
  for (auto const& [file, sha] : value.case_files_) {
    out.key(file).value(std::string_view{sha});
  }
  out.end_object();
  if (value.recordings_sha256_) {
    out.key("recordings_sha256").value(std::string_view{*value.recordings_sha256_});
  }
  out.end_object();
  return text_of(out);
}

auto digest(eval_summary const& value) -> std::string {
  return digest_of(canonical(value));
}

auto put_eval_case(database& target, std::string_view run_id, std::string_view writer_run_id, std::int64_t position,
                   eval_case const& value) -> std::expected<put_result, error> {
  if (auto checked = check_writer_identity(run_id, writer_run_id); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (position < 1 || position > static_cast<std::int64_t>(max_eval_cases)) {
    return invalid(std::format("position must be 1 to {}", max_eval_cases));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record an eval case"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored =
      find_digest(*connection, "select sha256 from eval_cases where run_id = ?1 and writer_run_id = ?2 and position = ?3",
                  {run_id, writer_run_id, position}, "look for the eval case");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (**stored == sha256) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict(std::format("eval case {}", position), std::format("run {} by writer {}", run_id, writer_run_id));
  }
  auto const scores = eval_scores_text(value.scores_);
  if (auto inserted = execute(*connection,
                              "insert into eval_cases (run_id, writer_run_id, position, name, verdict, scores_json, note, "
                              "sha256, recorded_at_ms, case_run_id) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
                              {run_id, writer_run_id, position, std::string_view{value.name_}, std::string_view{value.verdict_},
                               std::string_view{scores}, nullable(value.note_), std::string_view{sha256}, now_ms(),
                               nullable(value.case_run_id_)},
                              "record an eval case");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record an eval case"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto put_eval_summary(database& target, std::string_view run_id, std::string_view writer_run_id, eval_summary const& value)
    -> std::expected<put_result, error> {
  if (auto checked = check_writer_identity(run_id, writer_run_id); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record an eval summary"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = find_digest(*connection, "select sha256 from eval_summaries where run_id = ?1 and writer_run_id = ?2",
                            {run_id, writer_run_id}, "look for the eval summary");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (**stored == sha256) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict("the eval summary", std::format("run {} by writer {}", run_id, writer_run_id));
  }
  auto const models = string_map_text(value.models_);
  auto const files  = string_map_text(value.case_files_);
  if (auto inserted = execute(
          *connection,
          "insert into eval_summaries (run_id, writer_run_id, mode, models_json, spent_usd, ceiling_usd, cases, passed, failed, "
          "errors, skipped, eval_sha256, case_files_json, recordings_sha256, sha256, recorded_at_ms) "
          "values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16)",
          {run_id, writer_run_id, std::string_view{value.mode_}, std::string_view{models}, value.spent_usd_,
           optional_real(value.ceiling_usd_), value.cases_, value.passed_, value.failed_, value.errors_, value.skipped_,
           std::string_view{value.eval_sha256_}, std::string_view{files}, nullable(value.recordings_sha256_),
           std::string_view{sha256}, now_ms()},
          "record an eval summary");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record an eval summary"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto list_eval_cases(database& source, std::string_view run_id) -> std::expected<std::vector<stored_eval_case>, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return invalid(std::format("run id {}", *problem));
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return query_rows_in<stored_eval_case>(
      *connection, "eval_cases",
      std::format("select {} from eval_cases where run_id = ?1 order by position, recorded_at_ms, writer_run_id",
                  eval_case_columns),
      {run_id}, "read the eval cases of a run", stored_eval_case_of);
}

auto get_eval_summary(database& source, std::string_view run_id) -> std::expected<std::optional<stored_eval_summary>, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return invalid(std::format("run id {}", *problem));
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<stored_eval_summary>(
      *connection, "eval_summaries",
      std::format("select {} from eval_summaries where run_id = ?1 order by recorded_at_ms limit 1", eval_summary_columns),
      {run_id}, "read the eval summary of a run", stored_eval_summary_of));
}

// ---------------------------------------------------------------------------
// start choices, call states and resume notes

namespace {

constexpr auto max_start_models      = std::size_t{32};
constexpr auto max_request_key_bytes = std::size_t{256};

auto models_problem(start_models const& models) -> std::optional<std::string> {
  if (models.vendors_.size() + models.models_.size() > max_start_models) {
    return std::format("at most {} models can be chosen", max_start_models);
  }
  for (auto const* list : {&models.vendors_, &models.models_}) {
    for (auto const& [name, replacement] : *list) {
      if (auto problem = token_problem(name, 128)) {
        return std::format("a model choice's name {}", *problem);
      }
      if (auto problem = token_problem(replacement, 128)) {
        return std::format("a model choice's model {}", *problem);
      }
    }
  }
  return std::nullopt;
}

auto models_text(start_models const& models) -> std::string {
  json::writer out;
  out.begin_object().key("vendors").begin_object();
  for (auto const& [name, replacement] : models.vendors_) {
    out.key(name).value(std::string_view{replacement});
  }
  out.end_object().key("models").begin_object();
  for (auto const& [name, replacement] : models.models_) {
    out.key(name).value(std::string_view{replacement});
  }
  out.end_object().end_object();
  return text_of(out);
}

auto models_of(std::string_view text) -> std::expected<start_models, error> {
  auto const document = json::document::parse(text);
  if (!document) {
    return std::unexpected(corrupt("model choice"));
  }
  auto out = start_models{};
  for (auto const& [key, target] : {std::pair{"vendors", &out.vendors_}, std::pair{"models", &out.models_}}) {
    auto const object = document->root().at_key(key).and_then([](json::value const& v) { return v.get_object(); });
    if (!object) {
      return std::unexpected(corrupt("model choice"));
    }
    for (auto const member : *object) {
      auto replacement = member.value_.get<std::string>();
      if (!replacement) {
        return std::unexpected(corrupt("model choice"));
      }
      target->emplace(std::string{member.key_}, std::move(*replacement));
    }
  }
  return out;
}

constexpr auto start_choices_columns = std::string_view{"principal, request_key, resume_run_id, models_json, created_at_ms"};

auto start_choices_of(sqlite3_stmt* row) -> std::expected<start_choices_row, error> {
  auto models = models_of(column_text(row, 3));
  if (!models) {
    return std::unexpected(std::move(models.error()));
  }
  return start_choices_row{.principal_     = column_text(row, 0),
                           .request_key_   = column_text(row, 1),
                           .resume_run_id_ = optional_text(row, 2),
                           .models_        = std::move(*models),
                           .created_at_ms_ = sqlite3_column_int64(row, 4)};
}

auto start_choices_of_row(database& source, std::string_view principal, std::string_view request_key)
    -> std::expected<std::optional<start_choices_row>, error> {
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return first_of(query_rows_in<start_choices_row>(
      *connection, "start_choices",
      std::format("select {} from start_choices where principal = ?1 and request_key = ?2", start_choices_columns),
      {principal, request_key}, "read the choices of a start", start_choices_of));
}

auto check_start_key(std::string_view principal, std::string_view request_key) -> std::expected<void, error> {
  if (auto problem = token_problem(principal, max_identifier_bytes)) {
    return invalid(std::format("principal {}", *problem));
  }
  if (auto problem = token_problem(request_key, max_request_key_bytes)) {
    return invalid(std::format("request key {}", *problem));
  }
  return {};
}

} // namespace

auto put_start_choices(database& target, start_choices_row const& row) -> std::expected<void, error> {
  if (auto checked = check_start_key(row.principal_, row.request_key_); !checked) {
    return checked;
  }
  if (row.resume_run_id_) {
    if (auto problem = token_problem(*row.resume_run_id_, max_identifier_bytes)) {
      return invalid(std::format("resume run id {}", *problem));
    }
  }
  if (auto problem = models_problem(row.models_)) {
    return invalid(*problem);
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record the choices of a start"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto const present = start_choices_of_row(target, row.principal_, row.request_key_);
  if (!present) {
    return std::unexpected(present.error());
  }
  if (*present) {
    if ((*present)->resume_run_id_ == row.resume_run_id_ && (*present)->models_ == row.models_) {
      return {};
    }
    return conflict("the choices of the start", row.request_key_);
  }
  auto const models = models_text(row.models_);
  if (auto inserted = execute(*connection,
                              "insert into start_choices (principal, request_key, resume_run_id, models_json, created_at_ms) "
                              "values (?1, ?2, ?3, ?4, ?5)",
                              {std::string_view{row.principal_}, std::string_view{row.request_key_}, nullable(row.resume_run_id_),
                               std::string_view{models}, now_ms()},
                              "record the choices of a start");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  return commit_write(transaction, "record the choices of a start");
}

auto find_start_choices(database& source, std::string_view principal, std::string_view request_key)
    -> std::expected<std::optional<start_choices_row>, error> {
  if (auto checked = check_start_key(principal, request_key); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  return start_choices_of_row(source, principal, request_key);
}

namespace {

auto check_call_ids(std::string_view root_run_id, std::string_view run_id, std::string_view activity_id)
    -> std::expected<void, error> {
  for (auto const& [name, text] :
       {std::pair{"root run id", root_run_id}, std::pair{"run id", run_id}, std::pair{"activity id", activity_id}}) {
    if (auto problem = token_problem(text, max_identifier_bytes)) {
      return invalid(std::format("{} {}", name, *problem));
    }
  }
  return {};
}

} // namespace

auto put_call_state(database& target, call_state_row const& row) -> std::expected<void, error> {
  if (auto checked = check_call_ids(row.root_run_id_, row.run_id_, row.activity_id_); !checked) {
    return checked;
  }
  for (auto const& [name, commit] : {std::pair{"base commit", row.base_commit_}, std::pair{"state commit", row.state_commit_}}) {
    if (commit.size() != 40 ||
        !std::ranges::all_of(commit, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) {
      return invalid(std::format("{} must be 40 lowercase hexadecimal digits", name));
    }
  }
  if (row.store_path_.size() > 4096 || !row.store_path_.starts_with('/') || !sqlite::valid_utf8(row.store_path_)) {
    return invalid("store path must be an absolute path of at most 4096 bytes");
  }
  if (row.sequence_ == 0 || row.sequence_ > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return invalid("sequence must be at least 1");
  }
  if (row.source_run_id_.has_value() != row.source_activity_id_.has_value()) {
    return invalid("the source run and the source activity come together");
  }
  for (auto const* source : {&row.source_run_id_, &row.source_activity_id_}) {
    if (*source) {
      if (auto problem = token_problem(**source, max_identifier_bytes)) {
        return invalid(std::format("source {}", *problem));
      }
    }
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a call state"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto const present =
      find_digest(*connection, "select state_commit from call_states where root_run_id = ?1 and run_id = ?2 and activity_id = ?3",
                  {row.root_run_id_, row.run_id_, row.activity_id_}, "look for a call state");
  if (!present) {
    return std::unexpected(present.error());
  }
  if (*present) {
    if (**present == row.state_commit_) {
      return {};
    }
    return conflict("the call state", row.activity_id_);
  }
  if (auto inserted =
          execute(*connection,
                  "insert into call_states (root_run_id, run_id, activity_id, base_commit, state_commit, store_path, "
                  "sequence, recorded_at_ms, source_run_id, source_activity_id) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
                  {std::string_view{row.root_run_id_}, std::string_view{row.run_id_}, std::string_view{row.activity_id_},
                   std::string_view{row.base_commit_}, std::string_view{row.state_commit_}, std::string_view{row.store_path_},
                   static_cast<std::int64_t>(row.sequence_), row.recorded_at_ms_ == 0 ? now_ms() : row.recorded_at_ms_,
                   nullable(row.source_run_id_), nullable(row.source_activity_id_)},
                  "record a call state");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  return commit_write(transaction, "record a call state");
}

auto call_states(database& source, std::string_view root_run_id) -> std::expected<std::vector<call_state_row>, error> {
  if (auto problem = token_problem(root_run_id, max_identifier_bytes)) {
    return invalid(std::format("run id {}", *problem));
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  // A store written before migration 0018 has no source columns: its rows have no source.
  auto const named = column_present(*connection, "call_states", "source_run_id");
  if (!named) {
    return std::unexpected(named.error());
  }
  auto const sources = *named ? std::string_view{"source_run_id, source_activity_id"} : std::string_view{"null, null"};
  auto const select  = std::format(
      "select root_run_id, run_id, activity_id, base_commit, state_commit, store_path, sequence, recorded_at_ms, {} from "
      "call_states where root_run_id = ?1 order by sequence, run_id, activity_id",
      sources);
  return query_rows_in<call_state_row>(*connection, "call_states", select, {root_run_id}, "read the call states of a run",
                                       [](sqlite3_stmt* row) -> std::expected<call_state_row, error> {
                                         return call_state_row{.root_run_id_  = column_text(row, 0),
                                                               .run_id_       = column_text(row, 1),
                                                               .activity_id_  = column_text(row, 2),
                                                               .base_commit_  = column_text(row, 3),
                                                               .state_commit_ = column_text(row, 4),
                                                               .store_path_   = column_text(row, 5),
                                                               .sequence_ =
                                                                   static_cast<std::uint64_t>(sqlite3_column_int64(row, 6)),
                                                               .recorded_at_ms_     = sqlite3_column_int64(row, 7),
                                                               .source_run_id_      = optional_text(row, 8),
                                                               .source_activity_id_ = optional_text(row, 9)};
                                       });
}

auto put_resume_note(database& target, resume_note_row const& row) -> std::expected<void, error> {
  if (auto checked = check_call_ids(row.root_run_id_, row.run_id_, row.activity_id_); !checked) {
    return checked;
  }
  if (row.kind_ != "miss" && row.kind_ != "mixed_state") {
    return invalid("kind is not miss or mixed_state");
  }
  if (auto problem = token_problem(row.reason_, 64)) {
    return invalid(std::format("reason {}", *problem));
  }
  if (row.detail_.size() > max_eval_note_bytes || !sqlite::valid_utf8(row.detail_)) {
    return invalid("detail must be at most 512 bytes of UTF-8");
  }
  if (row.position_.size() > 16384 || !sqlite::valid_utf8(row.position_) || (!row.position_.empty() && row.kind_ != "miss")) {
    return invalid("position must be at most 16384 bytes of UTF-8, and only a miss has one");
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a resume note"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  if (auto written =
          execute(*connection,
                  // A note of the same kind for the same call is replaced, unless it is a miss that holds a place: the first miss
                  // of a call, which a process that continues the run rebuilds its prefix from, is never overwritten.
                  "insert into resume_notes (root_run_id, run_id, activity_id, kind, reason, detail, position, recorded_at_ms) "
                  "values (?1, ?2, ?3, ?4, ?5, ?6, nullif(?7, ''), ?8) "
                  "on conflict (root_run_id, run_id, activity_id, kind) do update set reason = excluded.reason, "
                  "detail = excluded.detail, position = excluded.position, recorded_at_ms = excluded.recorded_at_ms "
                  "where resume_notes.position is null",
                  {std::string_view{row.root_run_id_}, std::string_view{row.run_id_}, std::string_view{row.activity_id_},
                   std::string_view{row.kind_}, std::string_view{row.reason_}, std::string_view{row.detail_},
                   std::string_view{row.position_}, row.recorded_at_ms_ == 0 ? now_ms() : row.recorded_at_ms_},
                  "record a resume note");
      !written) {
    return std::unexpected(storage(written.error()));
  }
  return commit_write(transaction, "record a resume note");
}

auto resume_notes(database& source, std::string_view root_run_id) -> std::expected<std::vector<resume_note_row>, error> {
  if (auto problem = token_problem(root_run_id, max_identifier_bytes)) {
    return invalid(std::format("run id {}", *problem));
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return query_rows_in<resume_note_row>(
      *connection, "resume_notes",
      "select root_run_id, run_id, activity_id, kind, reason, detail, coalesce(position, ''), recorded_at_ms from resume_notes "
      "where root_run_id = ?1 "
      "order by recorded_at_ms, run_id, activity_id, kind",
      {root_run_id}, "read the resume notes of a run", [](sqlite3_stmt* row) -> std::expected<resume_note_row, error> {
        return resume_note_row{.root_run_id_    = column_text(row, 0),
                               .run_id_         = column_text(row, 1),
                               .activity_id_    = column_text(row, 2),
                               .kind_           = column_text(row, 3),
                               .reason_         = column_text(row, 4),
                               .detail_         = column_text(row, 5),
                               .position_       = column_text(row, 6),
                               .recorded_at_ms_ = sqlite3_column_int64(row, 7)};
      });
}

// ---------------------------------------------------------------------------
// Publications: what a workflow asks to publish, the gate that shows it and the pull request it opened

namespace {

auto lowercase_hex(std::string_view text, std::size_t length) -> bool {
  return text.size() == length &&
         std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

auto commit_id(std::string_view text) -> bool {
  return lowercase_hex(text, 40) || lowercase_hex(text, 64);
}

auto step_key_problem(std::string_view key) -> std::optional<std::string> {
  auto const allowed = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '/' ||
           c == '-';
  };
  if (key.empty() || key.size() > 160 || !std::ranges::all_of(key, allowed)) {
    return "must be 1 to 160 characters of A-Z, a-z, 0-9, '.', '_', '/' and '-'";
  }
  return std::nullopt;
}

auto account_name_problem(std::string_view name) -> std::optional<std::string> {
  auto const allowed = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  };
  if (name.empty() || name.size() > 100 || !std::ranges::all_of(name, allowed)) {
    return "must be 1 to 100 characters of A-Z, a-z, 0-9, '.', '_' and '-'";
  }
  return std::nullopt;
}

constexpr auto publication_columns =
    std::string_view{"run_id, publication_id, step_key, owner, repo, base, merge_base, branch, head, commit_count, title, body, "
                     "block, created_at_ms"};

auto stored_publication_of(sqlite3_stmt* row) -> std::expected<stored_publication, error> {
  return stored_publication{.run_id_        = column_text(row, 0),
                            .created_at_ms_ = sqlite3_column_int64(row, 13),
                            .content_       = publication{.publication_id_ = column_text(row, 1),
                                                          .step_key_       = column_text(row, 2),
                                                          .owner_          = column_text(row, 3),
                                                          .repo_           = column_text(row, 4),
                                                          .base_           = column_text(row, 5),
                                                          .merge_base_     = column_text(row, 6),
                                                          .branch_         = column_text(row, 7),
                                                          .head_           = column_text(row, 8),
                                                          .commit_count_   = sqlite3_column_int64(row, 9),
                                                          .title_          = column_text(row, 10),
                                                          .body_           = column_text(row, 11),
                                                          .block_          = column_text(row, 12)}};
}

auto same_content(publication const& a, publication const& b) -> bool {
  return a.step_key_ == b.step_key_ && a.owner_ == b.owner_ && a.repo_ == b.repo_ && a.base_ == b.base_ &&
         a.merge_base_ == b.merge_base_ && a.branch_ == b.branch_ && a.head_ == b.head_ && a.commit_count_ == b.commit_count_ &&
         a.title_ == b.title_ && a.body_ == b.body_ && a.block_ == b.block_;
}

auto read_publication(sqlite3* connection, std::string_view run_id, std::string_view publication_id)
    -> std::expected<std::optional<stored_publication>, error> {
  return first_of(query_rows_in<stored_publication>(
      connection, "publications",
      std::format("select {} from publications where run_id = ?1 and publication_id = ?2", publication_columns),
      {run_id, publication_id}, "read a publication", stored_publication_of));
}

auto get_publication_result_in(sqlite3* connection, std::string_view run_id, std::string_view publication_id)
    -> std::expected<std::optional<publication_result>, error> {
  return first_of(query_rows_in<publication_result>(
      connection, "publication_results",
      "select pr_number, node_id, url, head, branch, outcome from publication_results where run_id = ?1 and publication_id = ?2",
      {run_id, publication_id}, "read a publication's result", [](sqlite3_stmt* row) -> std::expected<publication_result, error> {
        return publication_result{.pr_number_ = sqlite3_column_int64(row, 0),
                                  .node_id_   = column_text(row, 1),
                                  .url_       = column_text(row, 2),
                                  .head_      = column_text(row, 3),
                                  .branch_    = column_text(row, 4),
                                  .outcome_   = column_text(row, 5)};
      }));
}

auto publication_problem_in(std::string_view run_id, std::string_view publication_id) -> std::optional<std::string> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return std::format("run id {}", *problem);
  }
  if (!lowercase_hex(publication_id, 64)) {
    return "publication id must be 64 lowercase hex digits";
  }
  return std::nullopt;
}

} // namespace

auto validate(publication const& value) -> std::expected<void, error> {
  if (!lowercase_hex(value.publication_id_, 64)) {
    return invalid("publication id must be 64 lowercase hex digits");
  }
  if (auto problem = step_key_problem(value.step_key_)) {
    return invalid(std::format("step key {}", *problem));
  }
  for (auto const* each : {&value.owner_, &value.repo_}) {
    if (auto problem = account_name_problem(*each)) {
      return invalid(std::format("owner and repository {}", *problem));
    }
  }
  for (auto const* each : {&value.base_, &value.branch_}) {
    if (auto problem = token_problem(*each, max_branch_bytes)) {
      return invalid(std::format("base and branch {}", *problem));
    }
  }
  if (!commit_id(value.merge_base_) || !commit_id(value.head_)) {
    return invalid("the merge base and the head must be 40 or 64 lowercase hex digits");
  }
  if (value.commit_count_ < 1 || value.commit_count_ > 64) {
    return invalid("the commit count must be 1 to 64");
  }
  if (auto problem = text_problem(value.title_, 256, false)) {
    return invalid(std::format("title {}", *problem));
  }
  if (value.body_.size() > 16384 || !sqlite::valid_utf8(value.body_)) {
    return invalid("body must be at most 16384 bytes of UTF-8");
  }
  if (value.block_.empty() || value.block_.size() > max_publication_block_bytes || !sqlite::valid_utf8(value.block_)) {
    return invalid(std::format("block must be 1 to {} bytes of UTF-8", max_publication_block_bytes));
  }
  return {};
}

auto put_publication(database& target, std::string_view run_id, publication const& value) -> std::expected<put_result, error> {
  if (auto problem = token_problem(run_id, max_identifier_bytes)) {
    return invalid(std::format("run id {}", *problem));
  }
  if (auto valid = validate(value); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a publication"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = read_publication(*connection, run_id, value.publication_id_);
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    if (same_content((*stored)->content_, value)) {
      return put_result{.sha256_ = value.publication_id_, .created_ = false};
    }
    return conflict("the publication", run_id);
  }
  if (auto inserted = execute(
          *connection,
          "insert into publications (run_id, publication_id, step_key, owner, repo, base, merge_base, branch, "
          "head, commit_count, title, body, block, created_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, "
          "?10, ?11, ?12, ?13, ?14)",
          {run_id, std::string_view{value.publication_id_}, std::string_view{value.step_key_}, std::string_view{value.owner_},
           std::string_view{value.repo_}, std::string_view{value.base_}, std::string_view{value.merge_base_},
           std::string_view{value.branch_}, std::string_view{value.head_}, value.commit_count_, std::string_view{value.title_},
           std::string_view{value.body_}, std::string_view{value.block_}, now_ms()},
          "record a publication");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record a publication"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = value.publication_id_, .created_ = true};
}

auto get_publication(database& source, std::string_view run_id, std::string_view publication_id)
    -> std::expected<std::optional<stored_publication>, error> {
  if (auto problem = publication_problem_in(run_id, publication_id)) {
    return invalid(*problem);
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return read_publication(*connection, run_id, publication_id);
}

auto put_gate(database& target, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
              gate const& value, std::string_view publication_id) -> std::expected<put_result, error> {
  if (auto checked = check_gate_identity(run_id, gate_run_id, gate_key); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto problem = publication_problem_in(run_id, publication_id)) {
    return invalid(*problem);
  }
  if (auto valid = validate_gate_up_to(value, max_publishing_gate_summary_bytes); !valid) {
    return std::unexpected(std::move(valid.error()));
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto sha256 = digest(value);

  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a gate that shows a publication"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto shown = read_publication(*connection, run_id, publication_id);
  if (!shown) {
    return std::unexpected(std::move(shown.error()));
  }
  if (!*shown) {
    return invalid(std::format("publication {} is not recorded for run {}", publication_id.substr(0, 12), run_id));
  }
  if (!value.summary_.contains((*shown)->content_.block_)) {
    return std::unexpected(
        error(error_code::publication_not_shown, "the gate's summary does not hold the publication's block, byte for byte"));
  }
  auto stored = find_digest(*connection, "select sha256 from gates where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3",
                            {run_id, gate_run_id, gate_key}, "look for the gate");
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  auto linked = find_digest(
      *connection, "select publication_id from gate_publications where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3",
      {run_id, gate_run_id, gate_key}, "look for the gate's publication");
  if (!linked) {
    return std::unexpected(std::move(linked.error()));
  }
  if (*stored) {
    if (**stored == sha256 && *linked && **linked == publication_id) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict("the gate", gate_where(run_id, gate_run_id, gate_key));
  }
  auto const answers = string_list_text(value.answers_);
  if (auto inserted = execute(*connection,
                              "insert into gates (run_id, gate_run_id, gate_key, name, summary, answers_json, opened_at_ms, "
                              "sha256) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)",
                              {run_id, gate_run_id, gate_key, std::string_view{value.name_}, std::string_view{value.summary_},
                               std::string_view{answers}, now_ms(), std::string_view{sha256}},
                              "record a gate");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto inserted = execute(
          *connection, "insert into gate_publications (run_id, gate_run_id, gate_key, publication_id) values (?1, ?2, ?3, ?4)",
          {run_id, gate_run_id, gate_key, publication_id}, "link a gate to its publication");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record a gate that shows a publication"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto get_gate_publication(database& source, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key)
    -> std::expected<std::optional<std::string>, error> {
  if (auto checked = check_gate_identity(run_id, gate_run_id, gate_key); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto const absent = table_missing(*connection, "gate_publications");
  if (!absent) {
    return std::unexpected(absent.error());
  }
  if (*absent) {
    return std::optional<std::string>{};
  }
  return find_digest(*connection,
                     "select publication_id from gate_publications where run_id = ?1 and gate_run_id = ?2 and gate_key = ?3",
                     {run_id, gate_run_id, gate_key}, "look for the gate's publication");
}

auto put_publication_result(database& target, std::string_view run_id, std::string_view publication_id,
                            publication_result const& value) -> std::expected<put_result, error> {
  if (auto problem = publication_problem_in(run_id, publication_id)) {
    return invalid(*problem);
  }
  if (value.pr_number_ < 1 || token_problem(value.node_id_, 128) || token_problem(value.url_, 512) || !commit_id(value.head_) ||
      token_problem(value.branch_, max_branch_bytes) || (value.outcome_ != "opened" && value.outcome_ != "adopted")) {
    return invalid("the publication's result does not hold a pull request number, node id, url, head, branch and outcome");
  }
  auto const connection = handle_of(target);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto const canonical_text = std::format("{}\n{}\n{}\n{}\n{}\n{}", value.pr_number_, value.node_id_, value.url_, value.head_,
                                          value.branch_, value.outcome_);
  auto       sha256         = digest_of(canonical_text);
  sqlite::writer_transaction transaction{*connection};
  if (auto begun = begin_write(transaction, "record a publication's result"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto stored = get_publication_result_in(*connection, run_id, publication_id);
  if (!stored) {
    return std::unexpected(std::move(stored.error()));
  }
  if (*stored) {
    auto const& have = **stored;
    if (have.pr_number_ == value.pr_number_ && have.node_id_ == value.node_id_ && have.url_ == value.url_ &&
        have.head_ == value.head_ && have.branch_ == value.branch_ && have.outcome_ == value.outcome_) {
      return put_result{.sha256_ = std::move(sha256), .created_ = false};
    }
    return conflict("the publication's result", run_id);
  }
  if (auto inserted =
          execute(*connection,
                  "insert into publication_results (run_id, publication_id, pr_number, node_id, url, head, branch, "
                  "outcome, recorded_at_ms) values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)",
                  {run_id, publication_id, value.pr_number_, std::string_view{value.node_id_}, std::string_view{value.url_},
                   std::string_view{value.head_}, std::string_view{value.branch_}, std::string_view{value.outcome_}, now_ms()},
                  "record a publication's result");
      !inserted) {
    return std::unexpected(storage(inserted.error()));
  }
  if (auto committed = commit_write(transaction, "record a publication's result"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return put_result{.sha256_ = std::move(sha256), .created_ = true};
}

auto get_publication_result(database& source, std::string_view run_id, std::string_view publication_id)
    -> std::expected<std::optional<publication_result>, error> {
  if (auto problem = publication_problem_in(run_id, publication_id)) {
    return invalid(*problem);
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  return get_publication_result_in(*connection, run_id, publication_id);
}

auto publication_approval(database& source, std::string_view run_id, std::string_view gate_run_id, std::string_view gate_key,
                          std::string_view publication_id) -> std::expected<approval, error> {
  if (auto checked = check_gate_identity(run_id, gate_run_id, gate_key); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  if (auto problem = publication_problem_in(run_id, publication_id)) {
    return invalid(*problem);
  }
  auto const connection = handle_of(source);
  if (!connection) {
    return std::unexpected(connection.error());
  }
  auto shown = read_publication(*connection, run_id, publication_id);
  if (!shown) {
    return std::unexpected(std::move(shown.error()));
  }
  if (!*shown) {
    return approval::publication_unknown;
  }
  auto gate_exists = gate_recorded(*connection, run_id, gate_run_id, gate_key);
  if (!gate_exists) {
    return std::unexpected(std::move(gate_exists.error()));
  }
  if (!*gate_exists) {
    return approval::gate_unknown;
  }
  auto linked = get_gate_publication(source, run_id, gate_run_id, gate_key);
  if (!linked) {
    return std::unexpected(std::move(linked.error()));
  }
  if (!*linked || **linked != publication_id) {
    return approval::gate_shows_another;
  }
  auto settled = get_gate_settlement(source, run_id, gate_run_id, gate_key);
  if (!settled) {
    return std::unexpected(std::move(settled.error()));
  }
  if (!*settled) {
    return approval::not_settled;
  }
  auto const& settlement = (*settled)->content_;
  if (settlement.decision_ != "approve" || !settlement.answer_id_) {
    return approval::not_approved;
  }
  auto answer = get_gate_answer(source, run_id, gate_run_id, gate_key, *settlement.answer_id_);
  if (!answer) {
    return std::unexpected(std::move(answer.error()));
  }
  if (!*answer || (*answer)->content_.decision_ != "approve") {
    return approval::not_approved;
  }
  auto record =
      get_action_record(source, run_id, "gate_answer", gate_answer_record_key(gate_run_id, gate_key, *settlement.answer_id_));
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  // The daemon marks an answer delivered only after the run took it, so a publish may run before that mark, or the daemon may
  // stop between: the answer row is what counts, and a record the run refused or that reaches no run does not.
  auto const taken = *record && ((*record)->state_ == action_state::delivered || (*record)->state_ == action_state::pending);
  if (!taken || (*record)->action_ != "publish") {
    return approval::not_approved;
  }
  auto actors = list_actors(source);
  if (!actors) {
    return std::unexpected(std::move(actors.error()));
  }
  auto const person = std::ranges::any_of(
      *actors, [&](actor const& each) { return each.actor_id_ == (*record)->actor_id_ && each.kind_ == actor_kind::person; });
  return person ? approval::approved : approval::not_approved;
}

} // namespace centurion::store
