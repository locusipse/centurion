module;

#include <sqlite3.h>

module centurion.store;

import std;

namespace centurion::store {
namespace {

constexpr std::array<std::uint64_t, 80> sha512_round_constants{
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

constexpr auto rotate_right(std::uint64_t value, unsigned count) noexcept -> std::uint64_t {
  return (value >> count) | (value << (64U - count));
}

auto sha384(std::string_view message) -> std::array<std::byte, 48> {
  std::vector<std::byte> padded;
  padded.reserve(message.size() + 256);
  for (const auto character : message) {
    padded.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
  }
  padded.push_back(std::byte{0x80});
  while ((padded.size() % 128U) != 112U) {
    padded.push_back(std::byte{0});
  }

  for (unsigned index = 0; index < 8U; ++index) {
    padded.push_back(std::byte{0});
  }
  const auto bit_length = static_cast<std::uint64_t>(message.size()) * 8ULL;
  for (unsigned index = 0; index < 8U; ++index) {
    const auto shift = 56U - (index * 8U);
    padded.push_back(static_cast<std::byte>((bit_length >> shift) & 0xffULL));
  }

  std::array<std::uint64_t, 8> state{
      0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
      0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
  };

  for (std::size_t block = 0; block < padded.size(); block += 128U) {
    std::array<std::uint64_t, 80> words{};
    for (std::size_t index = 0; index < 16U; ++index) {
      std::uint64_t word = 0;
      for (std::size_t byte = 0; byte < 8U; ++byte) {
        word = (word << 8U) | std::to_integer<std::uint64_t>(padded[block + (index * 8U) + byte]);
      }
      words[index] = word;
    }
    for (std::size_t index = 16; index < words.size(); ++index) {
      const auto value_15 = words[index - 15U];
      const auto value_2  = words[index - 2U];
      const auto sigma_0  = rotate_right(value_15, 1U) ^ rotate_right(value_15, 8U) ^ (value_15 >> 7U);
      const auto sigma_1  = rotate_right(value_2, 19U) ^ rotate_right(value_2, 61U) ^ (value_2 >> 6U);
      words[index]        = words[index - 16U] + sigma_0 + words[index - 7U] + sigma_1;
    }

    auto a = state[0];
    auto b = state[1];
    auto c = state[2];
    auto d = state[3];
    auto e = state[4];
    auto f = state[5];
    auto g = state[6];
    auto h = state[7];

    for (std::size_t index = 0; index < words.size(); ++index) {
      const auto sum_1       = rotate_right(e, 14U) ^ rotate_right(e, 18U) ^ rotate_right(e, 41U);
      const auto choose      = (e & f) ^ ((~e) & g);
      const auto temporary_1 = h + sum_1 + choose + sha512_round_constants[index] + words[index];
      const auto sum_0       = rotate_right(a, 28U) ^ rotate_right(a, 34U) ^ rotate_right(a, 39U);
      const auto majority    = (a & b) ^ (a & c) ^ (b & c);
      const auto temporary_2 = sum_0 + majority;
      h                      = g;
      g                      = f;
      f                      = e;
      e                      = d + temporary_1;
      d                      = c;
      c                      = b;
      b                      = a;
      a                      = temporary_1 + temporary_2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }

  std::array<std::byte, 48> digest{};
  for (std::size_t word = 0; word < 6U; ++word) {
    for (std::size_t byte = 0; byte < 8U; ++byte) {
      const auto shift           = static_cast<unsigned>(56U - (byte * 8U));
      digest[(word * 8U) + byte] = static_cast<std::byte>((state[word] >> shift) & 0xffULL);
    }
  }
  return digest;
}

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
} // namespace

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

auto apply_one(sqlite3* connection, const loaded_migration& migration) -> std::expected<void, error> {
  const auto started = std::chrono::steady_clock::now();
  if (auto result = execute_sql(connection, "BEGIN IMMEDIATE", "begin migration transaction"); !result) {
    return result;
  }
  if (auto result = execute_sql(connection, migration.up_sql, std::format("execute migration {}", migration.version)); !result) {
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

struct migrator::impl {
  std::filesystem::path         source;
  std::vector<loaded_migration> migrations;
};

error::error(error_code code, std::string message) : _code(code), _message(std::move(message)) {
}

auto error::code() const noexcept -> error_code {
  return _code;
}

auto error::message() const noexcept -> std::string_view {
  return _message;
}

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
    const auto checksum = sha384(*up_sql);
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

} // namespace centurion::store
