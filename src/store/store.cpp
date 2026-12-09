/// @file
/// @brief Centurion's store: location, migration, the plan record (ADR-0093).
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
import centurion.engine.store.sqlite;

namespace centurion::store {

namespace sqlite = engine::store::sqlite;
namespace json   = engine::json;

namespace {

constexpr std::size_t max_identifier_bytes = 128;
constexpr std::size_t max_steps            = 12;
constexpr std::size_t max_paths            = 16;
constexpr std::size_t max_checks           = 4;
constexpr std::size_t max_argv             = 16;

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
    if (!message.contains("locked") && !message.contains("busy")) {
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

using argument = std::variant<std::string_view, std::int64_t>;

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
    } else if (sqlite3_bind_int64(statement.get(), index, std::get<std::int64_t>(value)) != SQLITE_OK) {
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

} // namespace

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
  auto ran = set->run(target);
  if (!ran) {
    if (is_skew(ran.error())) {
      return std::unexpected(from_migrator(ran.error()));
    }
    // Another opener of a fresh file may have applied the version between our read of the version table and our write.
    ran = set->run(target);
    if (!ran) {
      return std::unexpected(from_migrator(ran.error()));
    }
  }
  auto status = set->status(target);
  if (!status) {
    return std::unexpected(from_migrator(status.error()));
  }
  for (auto const& migration : *status) {
    if (!migration.applied_) {
      return std::unexpected(error(error_code::migration_failed, std::format("migration {} is not applied", migration.version_)));
    }
  }
  return {};
}

auto open_writer(std::filesystem::path const& path) -> std::expected<database, error> {
  auto const descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (descriptor >= 0) {
    ::close(descriptor);
  } else if (errno != EEXIST) {
    return std::unexpected(
        error(error_code::store_unavailable, std::format("cannot create the store {}: {}", path.string(), std::strerror(errno))));
  }
  auto opened = open_connection(sqlite::options{.path_ = path, .create_ = true});
  if (!opened) {
    return std::unexpected(error(error_code::store_unavailable, std::string{opened.error().message()}));
  }
  if (auto migrated = migrate(*opened); !migrated) {
    return std::unexpected(std::move(migrated.error()));
  }
  return std::move(*opened);
}

auto open_reader(std::filesystem::path const& path) -> std::expected<std::optional<database>, error> {
  auto       failure = std::error_code{};
  auto const exists  = std::filesystem::exists(path, failure);
  if (failure) {
    return std::unexpected(
        error(error_code::store_unavailable, std::format("cannot look for the store {}: {}", path.string(), failure.message())));
  }
  if (!exists) {
    return std::optional<database>{};
  }
  auto opened = open_connection(sqlite::options{.path_ = path, .create_ = false});
  if (!opened) {
    return std::unexpected(error(error_code::store_unavailable, std::string{opened.error().message()}));
  }
  if (auto migrated = migrate(*opened); !migrated) {
    return std::unexpected(std::move(migrated.error()));
  }
  return std::optional<database>{std::move(*opened)};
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

} // namespace centurion::store
