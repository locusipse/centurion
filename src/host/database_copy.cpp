module;

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstdio>

module centurion.host.database_copy;

import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.store;
import std;

namespace centurion::host::database_copy {
namespace {

namespace fs   = std::filesystem;
namespace json = centurion::engine::json;

constexpr auto engine_name   = std::string_view{"engine.db"};
constexpr auto store_name    = std::string_view{"store.db"};
constexpr auto making_name   = std::string_view{"making"}; ///< Marks a folder that is not finished.
constexpr auto manifest_name = std::string_view{"copy.json"};
constexpr auto copy_format   = std::string_view{"centurion.db-backup.v1"};
constexpr auto unknown       = std::string_view{"unknown"};
// What Centurion 0.4.0 applies; it writes no version into the store.
constexpr auto unrecorded        = std::string_view{"0.4.0"};
constexpr auto unrecorded_engine = 13;
constexpr auto unrecorded_store  = 20;
constexpr auto use_wait          = std::chrono::seconds{5};
constexpr auto staging           = std::string_view{".restore-new"};
constexpr auto busy_wait         = std::chrono::seconds{10};
constexpr auto open_wait         = std::chrono::seconds{2};
constexpr auto spare             = std::uint64_t{1} << 20U;

auto fail(code which, std::string message) -> std::unexpected<failure> {
  return std::unexpected(failure{.code_ = which, .message_ = std::move(message)});
}

auto system_words(int error) -> std::string {
  return std::system_category().message(error);
}

auto with_suffix(fs::path const& path, std::string_view suffix) -> fs::path {
  auto out = path;
  out += suffix;
  return out;
}

/// A descriptor closed with its scope.
class descriptor {
  int _value;

public:
  explicit descriptor(int value) noexcept : _value(value) {
  }
  descriptor(descriptor&& other) noexcept : _value(std::exchange(other._value, -1)) {
  }
  descriptor(descriptor const&)                    = delete;
  auto operator=(descriptor const&) -> descriptor& = delete;
  auto operator=(descriptor&&) -> descriptor&      = delete;
  ~descriptor() {
    if (_value >= 0) {
      ::close(_value);
    }
  }
  [[nodiscard]] auto get() const noexcept -> int {
    return _value;
  }
};

/// Flushes a descriptor to the disk; on macOS through the drive's cache too, where the filesystem can.
auto flush(int open) -> bool {
#ifdef F_FULLFSYNC
  if (::fcntl(open, F_FULLFSYNC) == 0) {
    return true;
  }
#endif
  return ::fsync(open) == 0;
}

/// Writes a file or a folder's entries to the disk.
auto sync(fs::path const& path) -> std::expected<void, failure> {
  auto const open = descriptor{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (open.get() < 0 || !flush(open.get())) {
    return fail(code::failed, std::format("cannot write {} to the disk: {}", path.string(), system_words(errno)));
  }
  return {};
}

/// Replaces a file by @p text: whole, or not at all.
auto write_file(fs::path const& path, std::string_view text) -> std::expected<void, failure> {
  auto const part = with_suffix(path, ".part");
  {
    auto const open = descriptor{::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
    if (open.get() < 0 || ::write(open.get(), text.data(), text.size()) != static_cast<::ssize_t>(text.size()) ||
        !flush(open.get())) {
      auto const words = system_words(errno);
      ::unlink(part.c_str());
      return fail(code::failed, std::format("cannot write {}: {}", path.string(), words));
    }
  }
  if (::rename(part.c_str(), path.c_str()) != 0) {
    return fail(code::failed, std::format("cannot write {}: {}", path.string(), system_words(errno)));
  }
  return sync(path.parent_path());
}

auto file_sha256(fs::path const& path) -> std::expected<std::pair<std::uint64_t, std::string>, failure> {
  auto const    open = descriptor{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
  struct ::stat found{};
  if (open.get() < 0 || ::fstat(open.get(), &found) != 0 || !S_ISREG(found.st_mode)) {
    return fail(code::damaged, std::format("cannot read {}", path.string()));
  }
  auto const bytes = static_cast<std::size_t>(found.st_size);
  if (bytes == 0) {
    return std::pair{std::uint64_t{0}, engine::crypto::sha256_hex({})};
  }
  auto* const mapped = ::mmap(nullptr, bytes, PROT_READ, MAP_PRIVATE, open.get(), 0);
  if (mapped == MAP_FAILED) {
    return fail(code::failed, std::format("cannot read {}: {}", path.string(), system_words(errno)));
  }
  auto digest = engine::crypto::sha256_hex({static_cast<char const*>(mapped), bytes});
  ::munmap(mapped, bytes);
  return std::pair{static_cast<std::uint64_t>(bytes), std::move(digest)};
}

struct close_database {
  auto operator()(sqlite3* open) const noexcept -> void {
    sqlite3_close(open);
  }
};
using connection = std::unique_ptr<sqlite3, close_database>;

auto open_database(std::string const& name, int flags) -> std::expected<connection, std::string> {
  auto*      raw    = static_cast<sqlite3*>(nullptr);
  auto const result = sqlite3_open_v2(name.c_str(), &raw, flags, nullptr);
  auto       open   = connection{raw};
  if (result != SQLITE_OK) {
    return std::unexpected(std::string{raw != nullptr ? sqlite3_errmsg(raw) : sqlite3_errstr(result)});
  }
  sqlite3_busy_timeout(raw, static_cast<int>(std::chrono::milliseconds{busy_wait}.count()));
  return open;
}

auto is_damage(int result) -> bool {
  return (result & 0xff) == SQLITE_CORRUPT || (result & 0xff) == SQLITE_NOTADB;
}

/// What SQLite's integrity check says of an open database: nothing when it is sound, else its words and whether it is the
/// file that is at fault.
auto fault(sqlite3* open) -> std::optional<std::pair<std::string, bool>> {
  auto* statement = static_cast<sqlite3_stmt*>(nullptr);
  auto  result    = sqlite3_prepare_v2(open, "PRAGMA integrity_check", -1, &statement, nullptr);
  if (result != SQLITE_OK) {
    return std::pair{std::string{sqlite3_errmsg(open)}, is_damage(result)};
  }
  auto answer = std::string{};
  result      = sqlite3_step(statement);
  if (result == SQLITE_ROW) {
    auto const* text = sqlite3_column_text(statement, 0);
    answer           = text != nullptr ? reinterpret_cast<char const*>(text) : "";
    result           = sqlite3_step(statement);
  }
  auto words = answer.empty() || answer == "ok" ? std::string{sqlite3_errmsg(open)} : answer;
  sqlite3_finalize(statement);
  if (result == SQLITE_DONE && answer == "ok") {
    return std::nullopt;
  }
  return std::pair{std::move(words), is_damage(result) || (result == SQLITE_DONE && !answer.empty())};
}

/// The name that opens @p path as unchangeable: SQLite then makes and locks no file beside it.
auto unchanging(fs::path const& path) -> std::string {
  auto uri = std::string{"file:"};
  for (auto const byte : path.string()) {
    if (byte == '%' || byte == '?' || byte == '#') {
      uri += std::format("%{:02X}", static_cast<unsigned>(byte));
    } else {
      uri += byte;
    }
  }
  return uri + "?immutable=1";
}

/// Opens a database to read it, changing nothing. One with no log or journal is read as unchangeable, so that not even
/// an empty log appears beside it.
auto reading(fs::path const& path) -> std::expected<connection, std::string> {
  auto       error = std::error_code{};
  auto const file  = fs::canonical(path, error);
  auto const real  = error ? path : file; // the log lies beside the file a link leads to
  if (!fs::exists(fs::path{real.string() + "-wal"}, error) && !fs::exists(fs::path{real.string() + "-journal"}, error)) {
    return open_database(unchanging(real), SQLITE_OPEN_READONLY | SQLITE_OPEN_URI);
  }
  return open_database(path.string(), SQLITE_OPEN_READONLY);
}

/// Checks a database that nothing writes. It is opened as unchangeable, so that no file is made beside it.
auto check_database(fs::path const& path) -> std::expected<void, failure> {
  auto const wrong = [&](std::string_view words) {
    return fail(code::damaged, std::format("{} does not pass SQLite's check: {}", path.string(), words));
  };
  auto open = open_database(unchanging(path), SQLITE_OPEN_READONLY | SQLITE_OPEN_URI);
  if (!open) {
    return wrong(open.error());
  }
  if (auto found = fault(open->get())) {
    return wrong(found->first);
  }
  return {};
}

/// A standing database held so that no other connection, by whatever name it opened it, can read or write it. The file is
/// refused when one is open already. Closing changes nothing: no checkpoint is made and no file removed.
auto hold(fs::path const& path) -> std::expected<connection, failure> {
  auto const wrong = [&](int result, std::string_view words) {
    if (is_damage(result)) {
      return fail(code::damaged, std::format("{} is damaged: {}", path.string(), words));
    }
    if ((result & 0xff) == SQLITE_BUSY || (result & 0xff) == SQLITE_LOCKED) {
      return fail(code::busy,
                  std::format("{} is open in another program, such as a daemon started under another name of it. Stop it",
                              path.string()));
    }
    return fail(code::failed, std::format("cannot open {}: {}", path.string(), words));
  };
  auto* raw    = static_cast<sqlite3*>(nullptr);
  auto  result = sqlite3_open_v2(path.string().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
  auto  open   = connection{raw};
  if (result != SQLITE_OK) {
    return wrong(result, sqlite3_errstr(result));
  }
  if (sqlite3_db_readonly(raw, "main") != 0) {
    return fail(code::failed, std::format("{} cannot be written to, which holding it needs", path.string()));
  }
  sqlite3_busy_timeout(raw, static_cast<int>(std::chrono::milliseconds{open_wait}.count()));
  sqlite3_db_config(raw, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
  result = sqlite3_exec(raw,
                        "PRAGMA locking_mode=EXCLUSIVE; PRAGMA fullfsync=ON; PRAGMA checkpoint_fullfsync=ON;"
                        "BEGIN EXCLUSIVE; SELECT count(*) FROM sqlite_schema; COMMIT;",
                        nullptr, nullptr, nullptr);
  if (result != SQLITE_OK) {
    return wrong(result, sqlite3_errmsg(raw));
  }
  return open;
}

/// Copies the database at @p source into the new file @p target, with what is still in its write-ahead log.
auto backup(sqlite3* from, fs::path const& source, fs::path const& target) -> std::expected<void, failure> {
  auto const wrong = [&](std::string_view words, int result = SQLITE_OK) {
    return fail(is_damage(result) ? code::damaged : code::failed, std::format("cannot copy {}: {}", source.string(), words));
  };
  auto to = open_database(target.string(), SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_EXCLUSIVE);
  if (!to) {
    return wrong(to.error());
  }
  auto* const job = sqlite3_backup_init(to->get(), "main", from, "main");
  if (job == nullptr) {
    return wrong(sqlite3_errmsg(to->get()));
  }
  auto const deadline = std::chrono::steady_clock::now() + busy_wait;
  auto       result   = sqlite3_backup_step(job, -1);
  while ((result == SQLITE_BUSY || result == SQLITE_LOCKED) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    result = sqlite3_backup_step(job, -1);
  }
  auto const finished = sqlite3_backup_finish(job);
  if (result != SQLITE_DONE || finished != SQLITE_OK) {
    auto const why = result != SQLITE_DONE ? result : finished;
    return wrong(sqlite3_errstr(why), why);
  }
  // The last close writes a write-ahead log into the file and removes it.
  auto* const closing = to->release();
  if (sqlite3_close(closing) != SQLITE_OK) {
    return wrong("the copy could not be closed");
  }
  if (std::error_code error; fs::file_size(with_suffix(target, "-wal"), error) > 0 && !error) {
    return wrong("the copy kept a write-ahead log");
  }
  return {};
}

/// The bytes a database and its write-ahead log hold.
auto held_bytes(fs::path const& file) -> std::uint64_t {
  auto total = std::uint64_t{0};
  for (auto const& each : {file, with_suffix(file, "-wal")}) {
    auto       error = std::error_code{};
    auto const size  = fs::file_size(each, error);
    total += error ? 0 : size;
  }
  return total;
}

/// The nearest folder of @p path that is there.
auto existing(fs::path path) -> fs::path {
  auto error = std::error_code{};
  while (!path.empty() && !fs::is_directory(path, error) && path != path.parent_path()) {
    path = path.parent_path();
  }
  return path.empty() ? fs::path{"."} : path;
}

/// What is needed on each filesystem, by the folder something is written in.
auto room(std::vector<std::pair<fs::path, std::uint64_t>> const& needs, probes const& probe) -> std::expected<void, failure> {
  auto by_device = std::map<::dev_t, std::pair<fs::path, std::uint64_t>>{};
  for (auto const& [folder, bytes] : needs) {
    auto const    at = existing(folder);
    struct ::stat found{};
    if (::stat(at.c_str(), &found) != 0) {
      return fail(code::failed, std::format("cannot read {}: {}", at.string(), system_words(errno)));
    }
    auto& each = by_device[found.st_dev];
    each.first = at;
    each.second += bytes + bytes / 10;
  }
  for (auto const& [device, need] : by_device) {
    auto const& [at, bytes] = need;
    auto free               = std::uint64_t{0};
    if (probe.free_) {
      free = probe.free_(at);
    } else {
      struct ::statvfs space{};
      if (::statvfs(at.c_str(), &space) != 0) {
        return fail(code::failed, std::format("cannot find the free space of {}: {}", at.string(), system_words(errno)));
      }
      free = static_cast<std::uint64_t>(space.f_bavail) * static_cast<std::uint64_t>(space.f_frsize);
    }
    if (free < bytes + spare) {
      return fail(code::no_room, std::format("{} MB of free space are needed in {}, which has {} MB",
                                             ((bytes + spare) >> 20U) + 1, at.string(), free >> 20U));
    }
  }
  return {};
}

/// Takes one lock file: with the caller's descriptor of it, or by opening it.
auto lock_file(fs::path const& path, std::optional<int> passed) -> std::expected<std::optional<descriptor>, failure> {
  auto const busy = [&] {
    return fail(code::busy, std::format("a daemon or a run is at work: {} is held. Stop the daemon (`serve stop`) and wait "
                                        "for runs to end",
                                        path.string()));
  };
  if (passed) {
    struct ::stat open{};
    struct ::stat named{};
    if (::fstat(*passed, &open) != 0 || ::stat(path.c_str(), &named) != 0 || open.st_dev != named.st_dev ||
        open.st_ino != named.st_ino) {
      return fail(code::failed, std::format("descriptor {} is not open on {}", *passed, path.string()));
    }
    // The caller's own descriptor: a lock it holds through it is granted, and stays when this command ends.
    if (::flock(*passed, LOCK_EX | LOCK_NB) != 0) {
      return busy();
    }
    return std::nullopt;
  }
  auto open = descriptor{::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600)};
  if (open.get() < 0) {
    return fail(code::failed, std::format("cannot open {}: {}", path.string(), system_words(errno)));
  }
  if (::flock(open.get(), LOCK_EX | LOCK_NB) != 0) {
    return busy();
  }
  return std::optional<descriptor>{std::move(open)};
}

/// The locks a daemon and a run without one take, held until this is destroyed.
struct quiet {
  std::vector<descriptor> held_;
};

auto take_locks(selection const& files, caller_locks const& locks) -> std::expected<quiet, failure> {
  auto error = std::error_code{};
  auto out   = quiet{};
  fs::create_directories(files.named_.parent_path(), error);
  fs::create_directories(files.database_.parent_path(), error);
  // A daemon may serve the database under the name given or under the file's own.
  for (auto const& [suffix, passed] :
       {std::pair{std::string_view{".serve.lock"}, locks.serve_}, std::pair{std::string_view{".centuriond.lock"}, locks.work_}}) {
    auto const named = with_suffix(files.named_, suffix);
    auto       first = lock_file(named, passed);
    if (!first) {
      return std::unexpected(std::move(first.error()));
    }
    if (*first) {
      out.held_.push_back(std::move(**first));
    }
    auto const real = with_suffix(files.database_, suffix);
    if (real == named || fs::equivalent(real, named, error)) {
      continue; // One file under two names of its folder: it is locked already.
    }
    auto second = lock_file(real, std::nullopt);
    if (!second) {
      return std::unexpected(std::move(second.error()));
    }
    out.held_.push_back(std::move(**second));
  }
  return out;
}

auto both(selection const& files) -> std::array<std::pair<std::string_view, fs::path>, 2> {
  return {std::pair{engine_name, files.database_}, std::pair{store_name, files.store_}};
}

auto is_file(fs::path const& path) -> bool {
  auto error = std::error_code{};
  return fs::is_regular_file(path, error);
}

/// Whether there is a database file at @p path. Only its absence is "no file": a link that leads nowhere, as to a disk that
/// is not mounted, and anything that keeps it from being looked at are failures.
auto present(fs::path const& path) -> std::expected<bool, failure> {
  struct ::stat found{};
  if (::stat(path.c_str(), &found) == 0) {
    if (!S_ISREG(found.st_mode)) {
      return fail(code::failed, std::format("{} is not a file", path.string()));
    }
    return true;
  }
  if (errno != ENOENT) {
    return fail(code::failed, std::format("cannot look at {}: {}", path.string(), system_words(errno)));
  }
  for (auto at = path; at != at.parent_path(); at = at.parent_path()) {
    auto error = std::error_code{};
    if (fs::is_symlink(at, error) && ::stat(at.c_str(), &found) != 0) {
      return fail(code::failed, std::format("{} is a link that leads nowhere; what it should lead to may be on a disk that "
                                            "is not mounted",
                                            at.string()));
    }
  }
  return false;
}

/// A folder's name without a trailing separator.
auto folder_name(fs::path const& folder) -> fs::path {
  auto out = folder.lexically_normal();
  return !out.has_filename() && out != out.root_path() ? out.parent_path() : out;
}

/// Removes what a restore that was killed before its journal had staged.
auto drop_staged(selection const& files) -> void {
  for (auto const& [name, target] : both(files)) {
    auto ignored = std::error_code{};
    fs::remove(with_suffix(target, staging), ignored);
  }
}

/// Which file a name leads to; nothing when there is none.
auto identity(fs::path const& path) -> std::optional<std::pair<::dev_t, ::ino_t>> {
  struct ::stat found{};
  if (::stat(path.c_str(), &found) != 0) {
    return std::nullopt;
  }
  return std::pair{found.st_dev, found.st_ino};
}

using holds = std::array<connection, 2>;

/// Holds each database that is there. A damaged one is left without a hold and reported.
auto hold_both(selection const& files, holds& held, std::optional<failure>& damage) -> std::expected<void, failure> {
  for (auto at = std::size_t{0}; at < 2; ++at) {
    auto const path = both(files)[at].second;
    held[at].reset();
    if (!is_file(path)) {
      continue;
    }
    auto open = hold(path);
    if (open) {
      held[at] = std::move(*open);
    } else if (open.error().code_ == code::damaged) {
      damage = std::move(open.error());
    } else {
      return std::unexpected(std::move(open.error()));
    }
  }
  return {};
}

auto absent(fs::path const& folder) -> std::expected<void, failure> {
  auto error = std::error_code{};
  if (folder.empty() || fs::symlink_status(folder, error).type() != fs::file_type::not_found) {
    return fail(code::exists, std::format("{} is there already, or cannot be looked at; name a new folder", folder.string()));
  }
  return {};
}

auto now_text() -> std::string {
  return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
}

/// The first column of the first row of @p sql, through a connection that is open; nothing when there is none.
// The first value of a query: none when there is no database, no row, or the value is NULL. A query that fails is an
// error, never none.
auto value_of(sqlite3* open, std::string_view sql) -> std::expected<std::optional<std::string>, std::string> {
  if (open == nullptr) {
    return std::nullopt;
  }
  auto* statement = static_cast<sqlite3_stmt*>(nullptr);
  if (sqlite3_prepare_v2(open, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) != SQLITE_OK) {
    return std::unexpected(std::string{sqlite3_errmsg(open)});
  }
  auto out    = std::expected<std::optional<std::string>, std::string>{std::nullopt};
  auto result = sqlite3_step(statement);
  if (result == SQLITE_ROW) {
    if (auto const* text = sqlite3_column_text(statement, 0)) {
      out = std::optional{std::string{reinterpret_cast<char const*>(text)}};
    }
  } else if (result != SQLITE_DONE) {
    out = std::unexpected(std::string{sqlite3_errmsg(open)});
  }
  sqlite3_finalize(statement);
  return out;
}

// `value_of` for a table that the database of an earlier Centurion may not have: none without it.
auto from_table(sqlite3* open, std::string_view table, std::string_view sql)
    -> std::expected<std::optional<std::string>, std::string> {
  auto const there = value_of(open, std::format("select 1 from sqlite_master where type = 'table' and name = '{}'", table));
  if (!there || !*there) {
    return there;
  }
  return value_of(open, sql);
}

constexpr auto engine_begun = std::string_view{"select installed_on from _engine_migrations order by version limit 1"};
constexpr auto store_begun  = std::string_view{"select installed_on from _centurion_migrations order by version limit 1"};

/// The number a numbered folder has; nothing for another folder.
auto number_of(fs::path const& folder) -> std::optional<std::uint64_t> {
  auto const name   = folder.filename().string();
  auto       number = std::uint64_t{0};
  auto const read   = std::from_chars(name.data(), name.data() + name.size(), number);
  return read.ec == std::errc{} && read.ptr == name.data() + name.size() ? std::optional{number} : std::nullopt;
}

/// The next folder to make in @p folder. Numbered, so that a clock set back changes no order.
auto next_folder(fs::path const& folder) -> fs::path {
  auto last  = std::uint64_t{0};
  auto error = std::error_code{};
  for (auto const& each : fs::directory_iterator{folder, error}) {
    last = std::max(last, number_of(each.path()).value_or(0));
  }
  return folder / std::format("{:06}", last + 1);
}

/// `standing_version` through open connections, each null when there is no file.
auto version_of(selection const& files, sqlite3* engine, sqlite3* store, char const* query = store::newest_version_query)
    -> std::string {
  // A store that names another database, as after a folder was moved, says nothing of what used this one. A question
  // that fails says nothing either.
  auto const named = from_table(store, "store_identity", "select engine_database from store_identity");
  if (!named || (*named && **named != store::identity_of(files.database_))) {
    return std::string{unknown};
  }
  // A store whose record was found not to be trusted says so until a version records itself again.
  auto const last = from_table(store, "version_uses", store::last_version_query);
  if (!last || (*last && **last == unknown)) {
    return std::string{unknown};
  }
  auto recorded = from_table(store, "version_uses", query);
  if (!recorded) {
    return std::string{unknown};
  }
  if (*recorded) {
    return **recorded;
  }
  auto const newer = [](sqlite3* open, std::string_view table, int most) {
    if (open == nullptr) {
      return false;
    }
    auto const applied = value_of(open, std::format("select max(version) from {}", table));
    auto       number  = 0;
    if (!applied || !*applied) {
      return true; // It cannot be read, so nothing is claimed of it.
    }
    auto const& text = **applied;
    std::from_chars(text.data(), text.data() + text.size(), number);
    return number > most;
  };
  return newer(engine, "_engine_migrations", unrecorded_engine) || newer(store, "_centurion_migrations", unrecorded_store)
             ? std::string{unknown}
             : std::string{unrecorded};
}

/// What the database at @p older holds that the one at @p newer does not: the table, or why it cannot be told; empty
/// when everything is there. @p keys asks only for each row's key, for a database whose rows change as work goes on.
auto lacking(fs::path const& older, fs::path const& newer, bool keys) -> std::string {
  if (!is_file(older)) {
    return {};
  }
  auto const untold = std::string{"its contents cannot be compared"};
  auto       open   = is_file(newer) ? open_database(unchanging(newer), SQLITE_OPEN_READONLY | SQLITE_OPEN_URI)
                                     : std::unexpected(std::string{"absent"});
  if (!open) {
    return untold;
  }
  // Every row the query gives, its one column as text; nothing when it fails.
  auto const rows = [&](std::string const& sql) -> std::optional<std::vector<std::string>> {
    auto* statement = static_cast<sqlite3_stmt*>(nullptr);
    if (sqlite3_prepare_v2(open->get(), sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) {
      return std::nullopt;
    }
    auto out    = std::vector<std::string>{};
    auto result = sqlite3_step(statement);
    for (; result == SQLITE_ROW; result = sqlite3_step(statement)) {
      auto const* text = sqlite3_column_text(statement, 0);
      out.emplace_back(text == nullptr ? "" : reinterpret_cast<char const*>(text));
    }
    sqlite3_finalize(statement);
    return result == SQLITE_DONE ? std::optional{std::move(out)} : std::nullopt;
  };
  auto const quoted = [](std::string_view text, char mark) {
    auto out = std::string{mark};
    for (auto const byte : text) {
      out.append(byte == mark ? 2 : 1, byte);
    }
    return out + mark;
  };
  if (!rows(std::format("attach {} as old", quoted(unchanging(older), '\'')))) {
    return untold;
  }
  auto const tables = rows("select name from old.sqlite_master where type = 'table' and name not like 'sqlite^_%' escape '^'");
  if (!tables) {
    return untold;
  }
  for (auto const& table : *tables) {
    auto const info  = std::format("select name from pragma_table_info({}, 'old')", quoted(table, '\''));
    auto       names = keys ? rows(info + " where pk > 0 order by pk") : rows(info);
    if (names && names->empty()) {
      names = rows(info);
    }
    if (!names) {
      return untold;
    }
    auto columns = std::string{};
    for (auto const& name : *names) {
      columns += (columns.empty() ? "" : ", ") + quoted(name, '"');
    }
    auto const found =
        rows(std::format("select exists(select {0} from old.{1} except select {0} from main.{1})", columns, quoted(table, '"')));
    if (!found || found->size() != 1) {
      return std::format("its table {} cannot be compared", table);
    }
    if (found->front() != "0") {
      return std::format("its table {} holds what the newer one does not", table);
    }
  }
  return {};
}

/// A version's numbers, to order versions by.
auto numbers(std::string_view version) -> std::vector<std::uint64_t> {
  auto out = std::vector<std::uint64_t>{};
  for (auto const part : std::views::split(version, '.')) {
    auto number = std::uint64_t{0};
    std::from_chars(part.data(), part.data() + part.size(), number);
    out.push_back(number);
  }
  return out;
}

/// Writes a checked copy of the held databases into the new folder @p to. The locks are the caller's concern.
auto write_copy(selection const& files, holds const& held, fs::path const& to, std::string_view version,
                std::string_view written_by, bool set_aside, bool half, probes const& probe) -> std::expected<manifest, failure> {
  if (auto free = absent(to); !free) {
    return std::unexpected(std::move(free.error()));
  }
  if (!is_file(files.database_) && !is_file(files.store_)) {
    return fail(code::no_database,
                std::format("there is no database at {} and no store at {}", files.database_.string(), files.store_.string()));
  }
  auto const folder = fs::absolute(to).lexically_normal();
  auto const parent = folder.parent_path();
  if (auto enough = room({{parent, held_bytes(files.database_) + held_bytes(files.store_)}}, probe); !enough) {
    return std::unexpected(std::move(enough.error()));
  }
  auto error = std::error_code{};
  fs::create_directories(parent, error);
  if (::mkdir(folder.c_str(), 0700) != 0) {
    return fail(code::failed, std::format("cannot make {}: {}", folder.string(), system_words(errno)));
  }
  if (auto marked = write_file(folder / making_name, ""); !marked) {
    return std::unexpected(std::move(marked.error()));
  }
  auto const mark = from_table(held[1].get(), "store_marks", "select value from store_marks");
  if (!mark) {
    fs::remove_all(folder, error); // Made by this call.
    return fail(code::failed, std::format("cannot read {}: {}", files.store_.string(), mark.error()));
  }
  auto       out  = manifest{.folder_      = folder,
                             .version_     = std::string{version},
                             .written_by_  = std::string{written_by},
                             .made_        = now_text(),
                             .database_id_ = value_of(held[0].get(), engine_begun).value_or(std::nullopt).value_or(""),
                             .store_id_    = value_of(held[1].get(), store_begun).value_or(std::nullopt).value_or(""),
                             .store_mark_  = mark->value_or(""),
                             .files_       = {},
                             .set_aside_   = set_aside,
                             .half_        = half};
  auto const fill = [&]() -> std::expected<void, failure> {
    for (auto at = std::size_t{0}; at < 2; ++at) {
      auto const [name, source] = both(files)[at];
      auto each                 = record{.name_ = std::string{name}, .from_ = source};
      if (held[at]) {
        auto const target = folder / name;
        if (auto copied = backup(held[at].get(), source, target); !copied) {
          return copied;
        }
        if (::chmod(target.c_str(), 0600) != 0) {
          return fail(code::failed, std::format("cannot protect {}: {}", target.string(), system_words(errno)));
        }
        if (auto sound = check_database(target); !sound) {
          return sound;
        }
        if (auto written = sync(target); !written) {
          return written;
        }
        auto sum = file_sha256(target);
        if (!sum) {
          return std::unexpected(std::move(sum.error()));
        }
        std::tie(each.bytes_, each.sha256_) = std::move(*sum);
      }
      if (probe.reached_ && !probe.reached_("copied")) {
        return fail(code::failed, "stopped");
      }
      out.files_.push_back(std::move(each));
    }
    // Last: a folder without it is not a copy.
    if (auto written = write_file(folder / manifest_name, to_json(out) + "\n"); !written) {
      return written;
    }
    auto ignored = std::error_code{};
    fs::remove(folder / making_name, ignored);
    return sync(parent);
  };
  if (auto filled = fill(); !filled) {
    fs::remove_all(folder, error); // Made by this call.
    return std::unexpected(std::move(filled.error()));
  }
  return out;
}

/// Keeps the files as they are, byte for byte, with their logs, when no checked copy can be made of them. The folder holds no
/// `copy.json`, so it is never taken for a copy. No database may be held: closing a descriptor here would drop its lock.
auto keep_raw(selection const& files, fs::path const& to) -> std::expected<fs::path, failure> {
  auto const folder = fs::absolute(to).lexically_normal();
  auto       error  = std::error_code{};
  fs::create_directories(folder.parent_path(), error);
  if (::mkdir(folder.c_str(), 0700) != 0) {
    return fail(code::failed, std::format("cannot make {}: {}", folder.string(), system_words(errno)));
  }
  for (auto const& [name, source] : both(files)) {
    for (auto const* suffix : {"", "-wal", "-journal"}) {
      auto const from = with_suffix(source, suffix);
      if (!is_file(from)) {
        continue;
      }
      auto const target = folder / (std::string{name} + suffix);
      fs::copy_file(from, target, error);
      if (error || ::chmod(target.c_str(), 0600) != 0 || !sync(target)) {
        auto const words = error ? error.message() : system_words(errno);
        fs::remove_all(folder, error); // Made by this call.
        return fail(code::failed, std::format("cannot keep {}: {}", from.string(), words));
      }
    }
  }
  if (auto written = sync(folder); !written) {
    return std::unexpected(std::move(written.error()));
  }
  if (auto written = sync(folder.parent_path()); !written) {
    return std::unexpected(std::move(written.error()));
  }
  return folder;
}

auto text_of(json::value const& object, std::string_view key) -> std::optional<std::string> {
  auto const member = object.at_key(key);
  if (!member) {
    return std::nullopt;
  }
  auto const text = member->get<std::string_view>();
  return text ? std::optional<std::string>{std::string{*text}} : std::nullopt;
}

auto read_text(fs::path const& path) -> std::optional<std::string> {
  auto in = std::ifstream{path, std::ios::binary};
  if (!in) {
    return std::nullopt;
  }
  return std::string{std::istreambuf_iterator<char>{in}, {}};
}

/// Reads `copy.json`.
auto read_manifest(fs::path const& folder) -> std::expected<manifest, failure> {
  auto const wrong = [&] {
    return fail(code::not_a_copy, std::format("{} is not a finished copy: it holds no {} of the format {}", folder.string(),
                                              manifest_name, copy_format));
  };
  auto const text = read_text(folder / manifest_name);
  if (!text) {
    return wrong();
  }
  auto const document = json::document::parse(*text);
  if (!document) {
    return wrong();
  }
  auto const root    = document->root();
  auto const version = text_of(root, "version");
  auto const by      = text_of(root, "written_by");
  auto const made    = text_of(root, "made");
  auto const engine  = text_of(root, "database_id");
  auto const store   = text_of(root, "store_id");
  auto const kind    = text_of(root, "kind");
  auto const files   = root.at_key("files");
  if (text_of(root, "format") != copy_format || !version || !by || !made || !engine || !store || !kind || !files) {
    return wrong();
  }
  auto const list = files->get_array();
  if (!list || list->size() != 2) {
    return wrong();
  }
  auto const half = root.at_key("half").and_then([](json::value v) { return v.get<bool>(); });
  auto       out  = manifest{.folder_      = folder,
                             .version_     = *version,
                             .written_by_  = *by,
                             .made_        = *made,
                             .database_id_ = *engine,
                             .store_id_    = *store,
                             .store_mark_  = text_of(root, "store_mark").value_or(""),
                             .files_       = {},
                             .set_aside_   = *kind == "set-aside",
                             .half_        = half.value_or(false)};
  for (auto const item : *list) {
    auto const name  = text_of(item, "name");
    auto const from  = text_of(item, "from");
    auto const sha   = text_of(item, "sha256");
    auto const bytes = item.at_key("bytes").and_then([](json::value v) { return v.get<std::uint64_t>(); });
    if (!name || !from || !sha || !bytes || *name != (out.files_.empty() ? engine_name : store_name)) {
      return wrong();
    }
    out.files_.push_back({.name_ = *name, .from_ = *from, .bytes_ = *bytes, .sha256_ = *sha});
  }
  if (out.files_[0].sha256_.empty() && out.files_[1].sha256_.empty()) {
    return wrong();
  }
  return out;
}

/// The canonical name of a folder that may not be there.
auto full_name(fs::path const& folder) -> fs::path {
  auto error = std::error_code{};
  auto out   = fs::weakly_canonical(fs::absolute(folder), error);
  return (error ? fs::absolute(folder) : out).lexically_normal();
}

/// Everything about a copy that decides whether it can be put back.
auto usable(selection const& files, fs::path const& from) -> std::expected<manifest, failure> {
  auto const folder = full_name(from);
  auto       owed   = unfinished(files.database_);
  if (!owed) {
    return std::unexpected(std::move(owed.error()));
  }
  if (*owed && (!(**owed).moved_from_.empty() || (folder != (**owed).from_ && folder != (**owed).set_aside_))) {
    return fail(code::unfinished, advice(**owed, files.option_));
  }
  auto copied = read_manifest(folder);
  if (!copied) {
    return copied;
  }
  for (auto const& each : copied->files_) {
    if (each.sha256_.empty()) {
      continue;
    }
    auto const path = folder / each.name_;
    auto const sum  = file_sha256(path);
    if (!sum) {
      return std::unexpected(sum.error());
    }
    if (sum->first != each.bytes_ || sum->second != each.sha256_) {
      return fail(code::damaged, std::format("{} is not what {} records", path.string(), (folder / manifest_name).string()));
    }
    if (auto sound = check_database(path); !sound) {
      return std::unexpected(std::move(sound.error()));
    }
  }
  if (copied->files_[0].from_ != files.database_ || copied->files_[1].from_ != files.store_) {
    return fail(
        code::other_files,
        std::format("{} is a copy of {} and {}, and the files selected now are {} and {}. If their folder was moved, put it "
                    "back where it was to restore this copy",
                    folder.string(), copied->files_[0].from_.string(), copied->files_[1].from_.string(), files.database_.string(),
                    files.store_.string()));
  }
  // Removing what a link leads to would leave a link to nothing.
  for (auto at = std::size_t{0}; at < 2; ++at) {
    auto const& named = at == 0 ? files.named_ : files.named_store_;
    auto        error = std::error_code{};
    if (copied->files_[at].sha256_.empty() && is_file(both(files)[at].second) && fs::is_symlink(named, error)) {
      return fail(code::failed, std::format("the copy holds no {}, and {} is a link; replace the link by the file first",
                                            copied->files_[at].name_, named.string()));
    }
  }
  return copied;
}

/// What putting @p copied back writes beside the targets.
auto staged_needs(selection const& files, manifest const& copied) -> std::vector<std::pair<fs::path, std::uint64_t>> {
  return {{files.database_.parent_path(), copied.files_[0].bytes_}, {files.store_.parent_path(), copied.files_[1].bytes_}};
}

/// Follows the links of a file that may not be there, so that the file is replaced and not the link.
auto resolved(fs::path path) -> std::expected<fs::path, failure> {
  constexpr auto most  = 32;
  auto           error = std::error_code{};
  for (auto hop = 0; fs::is_symlink(path, error); ++hop) {
    auto const to = fs::read_symlink(path, error);
    if (error || hop == most) {
      return fail(code::failed, std::format("cannot follow the link {}", path.string()));
    }
    path = to.is_absolute() ? to : path.parent_path() / to;
  }
  return full_name(path);
}

} // namespace

auto check_locks(selection const& files, caller_locks const& locks) -> std::expected<void, failure> {
  for (auto const& [suffix, passed] :
       {std::pair{std::string_view{".serve.lock"}, locks.serve_}, std::pair{std::string_view{".centuriond.lock"}, locks.work_}}) {
    if (!passed) {
      continue;
    }
    auto const    path = with_suffix(files.named_, suffix);
    struct ::stat open{};
    struct ::stat named{};
    if (::fstat(*passed, &open) != 0 || ::stat(path.c_str(), &named) != 0 || open.st_dev != named.st_dev ||
        open.st_ino != named.st_ino) {
      return fail(code::failed, std::format("descriptor {} is not open on {}", *passed, path.string()));
    }
    // A lock held by someone is the caller's when its descriptor is granted it; one held by nobody is left so.
    auto const probe = descriptor{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    if (probe.get() >= 0 && ::flock(probe.get(), LOCK_SH | LOCK_NB) != 0 && ::flock(*passed, LOCK_EX | LOCK_NB) != 0) {
      return fail(code::busy, std::format("{} is held, and not through descriptor {}", path.string(), *passed));
    }
  }
  return {};
}

auto record_holds(std::filesystem::path const& database, std::string_view label, std::string_view own) -> bool {
  if (label == own) {
    return true;
  }
  auto const open = reading(database);
  if (!open) {
    return false;
  }
  auto const applied = value_of(open->get(), "select max(version) from _engine_migrations");
  if (!applied || !*applied) {
    return false;
  }
  auto        number = 0;
  auto const& text   = **applied;
  std::from_chars(text.data(), text.data() + text.size(), number);
  return number <= unrecorded_engine;
}

auto hold_quiet(selection const& files, caller_locks const& locks) -> std::expected<quiet_hold, failure> {
  auto taken = take_locks(files, locks);
  if (!taken) {
    return std::unexpected(std::move(taken.error()));
  }
  return quiet_hold{.held_ = std::make_shared<quiet>(std::move(*taken))};
}

auto code_name(code which) -> std::string_view {
  constexpr auto names = std::array<std::string_view, 14>{
      "busy",      "no_database", "exists",      "no_room",    "not_a_copy", "damaged",    "other_files",
      "no_backup", "several",     "unconfirmed", "unfinished", "failed",     "unreadable", "not_engine_database"};
  return names[static_cast<std::size_t>(which)];
}

auto select(std::filesystem::path const& database) -> std::expected<selection, failure> {
  auto const text = database.string();
  if (text.empty() || text == ":memory:" || text.starts_with("file:")) {
    return fail(code::no_database, std::format("`{}` names no database file", text));
  }
  auto const named = fs::absolute(database).lexically_normal();
  auto const store = centurion::store::environment_location(named);
  if (!store) {
    return fail(code::no_database, "no store is configured");
  }
  auto engine_file = resolved(named);
  auto store_file  = resolved(*store);
  if (!engine_file || !store_file) {
    return std::unexpected(!engine_file ? engine_file.error() : store_file.error());
  }
  for (auto const& each : {named, *store}) {
    if (auto found = present(each); !found) {
      return std::unexpected(std::move(found.error()));
    }
  }
  if (*engine_file == *store_file) {
    return fail(code::failed, std::format("the database and the store are one file, {}", engine_file->string()));
  }
  return selection{.database_    = std::move(*engine_file),
                   .store_       = std::move(*store_file),
                   .named_       = named,
                   .named_store_ = fs::absolute(*store).lexically_normal()};
}

auto snapshot(std::filesystem::path const& database, std::filesystem::path const& to) -> std::expected<void, failure> {
  auto       error = std::error_code{};
  auto const file  = fs::canonical(database, error);
  auto const real  = error ? database : file; // the log lies beside the file a link leads to
  // A database at rest has no log or journal. Reading it as unchangeable then leaves nothing beside it; what a writer does
  // meanwhile shows afterwards, and it is read again with a reader's locks.
  auto const stamp = [&]() -> std::optional<std::tuple<dev_t, ino_t, off_t, time_t, long>> {
    auto status = std::error_code{};
    for (auto const* suffix : {"-wal", "-journal"}) {
      if (fs::exists(fs::path{real.string() + suffix}, status) || status) {
        return std::nullopt;
      }
    }
    struct stat found{};
    if (::stat(real.c_str(), &found) != 0) {
      return std::nullopt;
    }
#ifdef __APPLE__
    auto const changed = found.st_mtimespec;
#else
    auto const changed = found.st_mtim;
#endif
    return std::tuple{found.st_dev, found.st_ino, found.st_size, changed.tv_sec, changed.tv_nsec};
  };
  if (auto const before = stamp()) {
    if (auto open = open_database(unchanging(real), SQLITE_OPEN_READONLY | SQLITE_OPEN_URI)) {
      auto taken = backup(open->get(), database, to);
      if (stamp() == before) {
        return taken;
      }
    }
    fs::remove(to, error);
  }
  auto open = open_database(database.string(), SQLITE_OPEN_READONLY);
  if (!open) {
    return fail(code::failed, std::format("cannot open {}: {}", database.string(), open.error()));
  }
  sqlite3_busy_timeout(open->get(), static_cast<int>(std::chrono::milliseconds{busy_wait}.count()));
  return backup(open->get(), database, to);
}

auto backups_folder(selection const& files) -> std::filesystem::path {
  return files.database_.parent_path() / "backups" / files.database_.filename();
}

auto behind(std::filesystem::path const& database) -> std::expected<bool, failure> {
  auto const cannot = [&](std::string_view why) {
    return fail(code::failed, std::format("cannot read {}: {}", database.string(), why));
  };
  auto open = reading(database);
  if (!open) {
    return cannot(open.error());
  }
  sqlite3_busy_timeout(open->get(), static_cast<int>(std::chrono::milliseconds{busy_wait}.count()));
  auto const found = from_table(open->get(), "_engine_migrations", "select max(version) from _engine_migrations");
  if (!found) {
    return cannot(found.error());
  }
  auto const& applied = *found;
  if (!applied) {
    return false;
  }
  auto const number = [](std::string_view text) {
    auto out = 0;
    std::from_chars(text.data(), text.data() + text.size(), out);
    return out;
  };
  auto newest = 0;
  for (auto const& each : engine::store::embedded_migration_files()) {
    newest = std::max(newest, number(each.name_));
  }
  return number(*applied) < newest;
}

namespace {

/// `version_of` through connections of its own.
auto version_in(selection const& files, char const* query) -> std::string {
  // Only for a caller that holds neither file: a second connection in this process would wait for the first, and
  // closing it would drop the process's locks on the file.
  auto open = std::array<connection, 2>{};
  for (auto at = std::size_t{0}; at < 2; ++at) {
    auto const path = both(files)[at].second;
    if (!is_file(path)) {
      continue;
    }
    auto opened = reading(path);
    if (!opened) {
      return std::string{unknown};
    }
    open[at] = std::move(*opened);
  }
  return version_of(files, open[0].get(), open[1].get(), query);
}

} // namespace

auto standing_version(selection const& files) -> std::string {
  return version_in(files, store::newest_version_query);
}

auto last_version(selection const& files) -> std::string {
  return is_file(files.database_) ? version_in(files, store::last_version_query) : std::string{unknown};
}

auto kept(selection const& files) -> std::vector<manifest> {
  auto found = std::map<std::uint64_t, manifest>{};
  auto error = std::error_code{};
  for (auto const& each : fs::directory_iterator{backups_folder(files), error}) {
    if (auto const number = number_of(each.path())) {
      if (auto read = read_manifest(full_name(each.path()))) {
        found.emplace(*number, std::move(*read));
      }
    }
  }
  auto out = std::vector<manifest>{};
  for (auto& [number, each] : std::views::reverse(found)) {
    out.push_back(std::move(each));
  }
  return out;
}

auto candidates(selection const& files) -> std::vector<manifest> {
  auto out = kept(files);
  std::erase_if(out, [&](manifest const& each) {
    return each.set_aside_ || each.version_ == unknown || each.files_[0].from_ != files.database_ ||
           each.files_[1].from_ != files.store_;
  });
  return out;
}

auto prune(selection const& files, manifest const& newest, caller_locks const& locks)
    -> std::expected<std::vector<older_backup>, failure> {
  auto const held = take_locks(files, locks);
  if (!held) {
    return std::unexpected(held.error());
  }
  auto out = std::vector<older_backup>{};
  // Nothing else is making a copy while the locks are held, so a marked folder with no manifest is left by a killed one.
  auto error = std::error_code{};
  auto left  = std::vector<fs::path>{};
  for (auto const& each : fs::directory_iterator{backups_folder(files), error}) {
    if (number_of(each.path()) && fs::exists(each.path() / making_name) && !fs::exists(each.path() / manifest_name)) {
      left.push_back(each.path());
    }
  }
  for (auto const& folder : left) {
    fs::remove_all(folder, error);
    out.push_back({.backup_  = {.folder_ = folder},
                   .removed_ = !error,
                   .why_     = error ? "an unfinished copy that could not be removed" : "an unfinished copy"});
  }
  auto older = kept(files);
  std::erase_if(older,
                [&](manifest const& each) { return each.set_aside_ || number_of(each.folder_) >= number_of(newest.folder_); });
  if (older.empty()) {
    return out;
  }
  // Why a backup is not of the same files as the newest; empty when it is.
  auto const foreign = [&](manifest const& each) -> std::string {
    if (each.version_ == unknown) {
      return "which Centurion it is for is not known";
    }
    if (each.files_[0].from_ != files.database_ || each.files_[1].from_ != files.store_) {
      return "it was made of other files";
    }
    if (newest.database_id_.empty() || each.database_id_ != newest.database_id_) {
      return "it is of another database";
    }
    // A backup made before the store had a mark has only its time to go by.
    if (newest.store_id_.empty() || each.store_id_ != newest.store_id_ ||
        (!each.store_mark_.empty() && each.store_mark_ != newest.store_mark_)) {
      return "it is of another store";
    }
    return {};
  };
  // The versions that can be gone back to: only a backup that passes its check counts.
  auto versions = std::set<std::vector<std::uint64_t>>{};
  for (auto const& each : candidates(files)) {
    if (foreign(each).empty() && usable(files, each.folder_)) {
      versions.insert(numbers(each.version_));
    }
  }
  auto const sound = usable(files, newest.folder_);
  for (auto& each : older) {
    auto const why = [&]() -> std::string {
      if (!sound || newest.version_ == unknown) {
        return std::format("{} does not pass its check, or is of an unknown version", newest.folder_.string());
      }
      if (auto reason = foreign(each); !reason.empty()) {
        return reason;
      }
      auto const newer = std::ranges::distance(versions.upper_bound(numbers(each.version_)), versions.end());
      if (each.version_ != newest.version_ && newer < 2) {
        return std::format("it is for Centurion {}, which cannot read a newer one", each.version_);
      }
      if (auto const read = usable(files, each.folder_); !read) {
        return read.error().message_;
      }
      // Rows of the engine's database change as runs go on, and each change adds an event with a key of its own.
      if (auto reason = lacking(each.folder_ / engine_name, newest.folder_ / engine_name, true); !reason.empty()) {
        return reason;
      }
      if (auto reason = lacking(each.folder_ / store_name, newest.folder_ / store_name, false); !reason.empty()) {
        return reason;
      }
      return {};
    }();
    auto removed = false;
    if (why.empty()) {
      auto gone = std::error_code{};
      // Without its manifest it is no backup, so a removal that stops half way leaves none that looks whole, and the
      // mark has the next one finish it.
      fs::rename(each.folder_ / manifest_name, each.folder_ / making_name, gone);
      if (!gone) {
        fs::remove_all(each.folder_, gone);
      }
      removed = !gone;
    }
    out.push_back({.backup_  = std::move(each),
                   .removed_ = removed,
                   .why_     = removed ? std::string{} : (why.empty() ? std::string{"it could not be removed"} : why)});
  }
  return out;
}

auto backup(selection const& files, std::string_view written_by, caller_locks const& locks, probes const& probe)
    -> std::expected<manifest, failure> {
  auto const held = take_locks(files, locks);
  if (!held) {
    return std::unexpected(held.error());
  }
  auto const owed = unfinished(files.database_);
  if (!owed) {
    return std::unexpected(owed.error());
  }
  if (*owed) {
    return fail(code::unfinished, advice(**owed, files.option_));
  }
  drop_staged(files);
  auto open   = holds{};
  auto damage = std::optional<failure>{};
  if (auto taken = hold_both(files, open, damage); !taken) {
    return std::unexpected(std::move(taken.error()));
  }
  if (damage) {
    return std::unexpected(std::move(*damage));
  }
  return write_copy(files, open, next_folder(backups_folder(files)), version_of(files, open[0].get(), open[1].get()), written_by,
                    false, false, probe);
}

namespace {} // namespace

auto standing(selection const& files) -> std::string {
  auto out = std::string{"none"};
  for (auto const& [name, path] : both(files)) {
    if (!is_file(path)) {
      continue;
    }
    auto open  = reading(path);
    auto found = open ? fault(open->get()) : std::optional<std::pair<std::string, bool>>{std::pair{open.error(), false}};
    if (found && found->second) {
      return "damaged";
    }
    out = found || out == "unknown" ? "unknown" : "sound";
  }
  return out;
}

namespace {

/// The words for a damaged database that stands, which a restore refuses.
auto damaged_standing(selection const& files, failure why) -> failure {
  why.message_ += std::format(". It cannot be set aside as a checked copy, so nothing was changed. To put the copy back anyway: "
                              "stop everything that uses the database, move {0} and {1}, each with its -wal, -shm and -journal "
                              "files, into a folder of your own and keep them, make an empty file in the place of each, and run "
                              "the restore again",
                              files.database_.string(), files.store_.string());
  return why;
}

} // namespace

auto check(selection const& files, std::filesystem::path const& from, probes const& probe) -> std::expected<checked, failure> {
  auto copied = usable(files, folder_name(from));
  if (!copied) {
    return std::unexpected(std::move(copied.error()));
  }
  auto needs = staged_needs(files, *copied);
  // What stands is copied first; where is not said yet, so it is counted beside the copy.
  needs.emplace_back(copied->folder_.parent_path(), held_bytes(files.database_) + held_bytes(files.store_));
  auto const enough = room(needs, probe);
  if (!enough && enough.error().code_ != code::no_room) {
    return std::unexpected(enough.error());
  }
  return checked{
      .copy_ = std::move(*copied), .no_room_ = enough ? std::string{} : enough.error().message_, .standing_ = standing(files)};
}

auto restore(selection const& files, std::filesystem::path const& from, std::string_view written_by, caller_locks const& locks,
             probes const& probe) -> std::expected<std::filesystem::path, failure> {
  auto const held = take_locks(files, locks);
  if (!held) {
    return std::unexpected(held.error());
  }
  // No command may be between asking and opening while the files are replaced.
  auto const alone = hold_use(files.database_, true, use_wait);
  if (!alone) {
    return std::unexpected(alone.error());
  }
  auto owed = unfinished(files.database_);
  if (!owed) {
    return std::unexpected(owed.error());
  }
  if (!*owed) {
    drop_staged(files);
    auto ignored = std::error_code{};
    fs::remove(journal_file(files.database_), ignored); // Of a restore that ended.
  }
  auto const copied = usable(files, folder_name(from));
  if (!copied) {
    return std::unexpected(copied.error());
  }
  auto const keep     = next_folder(backups_folder(files));
  auto const standing = is_file(files.database_) || is_file(files.store_);
  auto       needs    = staged_needs(files, *copied);
  if (standing) {
    needs.emplace_back(fs::absolute(keep).parent_path(), held_bytes(files.database_) + held_bytes(files.store_));
  }
  if (auto enough = room(needs, probe); !enough) {
    return std::unexpected(std::move(enough.error()));
  }
  // What is replaced must be what is set aside here, so a file moved over one of these later stops the restore.
  auto const found = std::array{identity(files.database_), identity(files.store_)};
  // Before the first change: nothing else has the files open, under this name or another.
  auto open   = holds{};
  auto damage = std::optional<failure>{};
  if (auto taken = hold_both(files, open, damage); !taken) {
    return std::unexpected(std::move(taken.error()));
  }
  // Read under the holds: what the files that stand are of.
  auto const used  = *owed ? (**owed).standing_ : version_of(files, open[0].get(), open[1].get());
  auto       aside = fs::path{};
  if (standing && !damage) {
    auto kept = write_copy(files, open, keep, used, written_by, true, owed->has_value(), probe);
    if (kept) {
      aside = full_name(kept->folder_);
    } else if (kept.error().code_ == code::damaged) {
      damage = std::move(kept.error());
    } else {
      return std::unexpected(std::move(kept.error()));
    }
  }
  if (damage) {
    if (!*owed) {
      return std::unexpected(damaged_standing(files, std::move(*damage)));
    }
    // Both sound copies exist already, so the half state is kept as it is and the restore goes on.
    open      = holds{};
    auto kept = keep_raw(files, keep);
    if (!kept) {
      return std::unexpected(std::move(kept.error()));
    }
    aside = full_name(*kept);
    if (auto taken = hold_both(files, open, damage); !taken) {
      return std::unexpected(std::move(taken.error()));
    }
  }
  auto const reached = [&](std::string_view step) { return !probe.reached_ || probe.reached_(step); };
  auto const stopped = [] { return fail(code::failed, "stopped"); };
  if (!reached("set-aside")) {
    return stopped();
  }

  auto error  = std::error_code{};
  auto staged = std::vector<fs::path>{};
  // Only while there is no note: with one, a missing staged file means its target has been replaced.
  auto const fresh = !*owed;
  auto const drop  = [&] {
    if (!fresh) {
      return;
    }
    for (auto const& each : staged) {
      fs::remove(each, error);
    }
    if (!aside.empty()) {
      fs::remove_all(aside, error); // Made by this call, and nothing was changed.
    }
  };
  for (auto at = std::size_t{0}; at < 2; ++at) {
    auto const [name, target] = both(files)[at];
    auto const beside         = with_suffix(target, staging);
    fs::create_directories(target.parent_path(), error);
    staged.push_back(beside);
    fs::remove(beside, error); // Left by a restore that was stopped.
    auto copy_error = std::error_code{};
    // A file the copy does not hold is staged as an empty one, which only stands for a target still to be removed.
    if (copied->files_[at].sha256_.empty()) {
      if (auto written = write_file(beside, ""); !written) {
        drop();
        return std::unexpected(std::move(written.error()));
      }
    } else {
      fs::copy_file(copied->folder_ / name, beside, copy_error);
    }
    if (copy_error || ::chmod(beside.c_str(), 0600) != 0 || !sync(beside)) {
      drop();
      return fail(code::failed, std::format("cannot write {}: {}; the databases are as they were", beside.string(),
                                            copy_error ? copy_error.message() : system_words(errno)));
    }
  }
  if (!reached("staged")) {
    return stopped();
  }
  if (!*owed) {
    *owed    = journal{.from_      = copied->folder_,
                       .for_       = copied->version_,
                       .set_aside_ = aside,
                       .standing_  = used,
                       .file_      = journal_file(files.database_)};
    auto out = json::writer{};
    out.begin_object().key("format").value("centurion.db-restore-journal.v1");
    out.key("from").value((**owed).from_.string()).key("for").value((**owed).for_);
    out.key("set_aside").value((**owed).set_aside_.string()).key("standing").value((**owed).standing_);
    out.key("staged").begin_array();
    for (auto const& each : staged) {
      out.value(each.string());
    }
    out.end_array().end_object();
    if (auto written = write_file(journal_file(files.database_), out.finish().value_or("")); !written) {
      // It may be in place although the folder could not be written to the disk.
      if (fs::exists(journal_file(files.database_), error)) {
        return fail(code::unfinished, std::format("{}. {}", written.error().message_, advice(**owed, files.option_)));
      }
      drop();
      return std::unexpected(std::move(written.error()));
    }
  }
  auto const half = [&](std::string_view words) {
    return fail(code::unfinished, std::format("{}. {}", words, advice(**owed, files.option_)));
  };
  if (!reached("journal")) {
    return half("stopped");
  }
  for (auto at = std::size_t{0}; at < 2; ++at) {
    auto const target  = both(files)[at].second;
    auto const changed = [&] { return identity(target) != found[at]; };
    auto const swapped = [&] { return std::format("{} was replaced by another file while the restore ran", target.string()); };
    if (changed()) {
      return half(swapped());
    }
    // What is still in the log goes into the file first, so that the file is whole by itself whenever this is stopped. A
    // damaged file's log is kept in what was set aside.
    if (open[at] &&
        sqlite3_wal_checkpoint_v2(open[at].get(), "main", SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr) != SQLITE_OK && !damage) {
      return half(std::format("cannot write the log of {} into it: {}", target.string(), sqlite3_errmsg(open[at].get())));
    }
    if (!reached("checkpointed")) {
      return half("stopped");
    }
    // A log or journal of the file that goes would be read into the one that comes.
    for (auto const* suffix : {"-wal", "-shm", "-journal"}) {
      auto gone = std::error_code{};
      fs::remove(with_suffix(target, suffix), gone);
      if (gone) {
        return half(std::format("cannot remove {}{}: {}", target.string(), suffix, gone.message()));
      }
    }
    if (!reached("cleared")) {
      return half("stopped");
    }
    if (changed()) {
      return half(swapped());
    }
    auto moved = std::error_code{};
    if (copied->files_[at].sha256_.empty()) {
      fs::remove(target, moved);
      if (!moved) {
        fs::remove(with_suffix(target, staging), moved);
      }
    } else {
      fs::rename(with_suffix(target, staging), target, moved);
    }
    if (moved) {
      return half(std::format("cannot replace {}: {}", target.string(), moved.message()));
    }
    if (auto written = sync(target.parent_path()); !written) {
      return half(written.error().message_);
    }
    open[at].reset();
    if (!reached("replaced")) {
      return half("stopped");
    }
  }
  auto gone = std::error_code{};
  fs::remove(journal_file(files.database_), gone);
  if (gone) {
    return half(std::format("cannot remove {}: {}", journal_file(files.database_).string(), gone.message()));
  }
  if (auto written = sync(files.database_.parent_path()); !written) {
    return std::unexpected(std::move(written.error()));
  }
  return aside;
}

auto hold_use(std::filesystem::path const& database, bool alone, std::chrono::milliseconds wait)
    -> std::expected<use_hold, failure> {
  auto error = std::error_code{};
  auto real  = fs::weakly_canonical(database, error);
  if (error) {
    real = database;
  }
  auto const path = with_suffix(real, ".use.lock");
  auto       open = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  // A folder or a file the command may not write still lets it take the lock, which needs no writing.
  if (open < 0 && (errno == EACCES || errno == EROFS)) {
    open = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  }
  if (open < 0) {
    if (errno == ENOENT) {
      return use_hold{};
    }
    return fail(code::failed, std::format("cannot open {}: {}", path.string(), system_words(errno)));
  }
  auto       out   = use_hold{.held_ = std::shared_ptr<void>{nullptr, [open](void*) { ::close(open); }}};
  auto const until = std::chrono::steady_clock::now() + wait;
  while (::flock(open, (alone ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
    if (errno != EWOULDBLOCK && errno != EINTR) {
      return fail(code::failed, std::format("cannot lock {}: {}", path.string(), system_words(errno)));
    }
    if (std::chrono::steady_clock::now() >= until) {
      return fail(code::busy, alone ? "a command is using the database: stop what asks it over and over, such as a watch, "
                                      "and try again"
                                    : "a restore is at work on the database; try again when it has ended");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  return out;
}

auto journal_file(std::filesystem::path const& database) -> std::filesystem::path {
  auto const file = resolved(database);
  return with_suffix(file ? *file : database, ".restore.json");
}

auto unfinished(std::filesystem::path const& database) -> std::expected<std::optional<journal>, failure> {
  if (auto const followed = resolved(database); !followed) {
    return std::unexpected(followed.error());
  }
  auto const file  = journal_file(database);
  auto       error = std::error_code{};
  if (fs::symlink_status(file, error).type() == fs::file_type::not_found) {
    return std::nullopt;
  }
  auto const wrong = [&] {
    return fail(code::unfinished, std::format("{} says that a restore is unfinished and cannot be read", file.string()));
  };
  auto const text = read_text(file);
  if (!text) {
    return wrong();
  }
  auto const document = json::document::parse(*text);
  if (!document) {
    return wrong();
  }
  auto const root      = document->root();
  auto const from      = text_of(root, "from");
  auto const for_name  = text_of(root, "for");
  auto const set_aside = text_of(root, "set_aside");
  auto const standing  = text_of(root, "standing");
  if (!from || !for_name || !set_aside || !standing) {
    return wrong();
  }
  // Every staged file gone means both targets were replaced: only the note is left, and it is not heeded. They are looked
  // for where the files are now as well, so that a home moved half way still counts.
  auto moved = fs::path{};
  if (auto const listed = root.at_key("staged").and_then([](json::value v) { return v.get_array(); })) {
    auto const store = store::environment_location(database);
    auto       any   = false;
    auto       at    = 0;
    for (auto const each : *listed) {
      auto const path   = each.get<std::string>();
      auto       unseen = std::error_code{};
      if (!path) {
        any = true;
      } else {
        auto const name = fs::path{*path}.filename();
        any             = any || fs::exists(*path, unseen) || fs::exists(file.parent_path() / name, unseen) ||
                          (store && fs::exists(store->parent_path() / name, unseen));
        // The first is beside the database, as the note is.
        if (at == 0 && fs::path{*path}.parent_path() != file.parent_path()) {
          moved = fs::path{*path}.parent_path();
        }
      }
      ++at;
    }
    if (!any) {
      return std::nullopt;
    }
  }
  return journal{
      .from_ = *from, .for_ = *for_name, .set_aside_ = *set_aside, .standing_ = *standing, .file_ = file, .moved_from_ = moved};
}

auto advice(journal const& owed, std::string_view option) -> std::string {
  // The command in the words: spelled out whole where the database has to be named.
  auto const restore = option.empty() ? std::string{"db restore"} : std::format("centurion {}db restore", option);
  auto       out     = std::string{"A restore is unfinished, and the database and the store may be of different times. "};
  if (!owed.moved_from_.empty()) {
    out += std::format("The files were moved since it began: move them back to {} first. ", owed.moved_from_.string());
  }
  out += std::format("Finish it with `{}`", restore);
  if (!owed.set_aside_.empty()) {
    out += std::format(", or undo it with `{} --from {}`", restore, owed.set_aside_.string());
  } else {
    out += std::format(". Nothing stood before it began, so if {} is gone, delete the database, the store and {}",
                       owed.from_.string(), owed.file_.string());
  }
  return out;
}

auto to_json(manifest const& copied, std::vector<older_backup> const* older) -> std::string {
  auto out = json::writer{};
  out.begin_object().key("format").value(copy_format).key("folder").value(copied.folder_.string());
  out.key("version").value(copied.version_).key("written_by").value(copied.written_by_).key("made").value(copied.made_);
  out.key("kind").value(copied.set_aside_ ? "set-aside" : "backup");
  out.key("database_id")
      .value(copied.database_id_)
      .key("store_id")
      .value(copied.store_id_)
      .key("store_mark")
      .value(copied.store_mark_);
  if (copied.half_) {
    out.key("half").value(true);
  }
  out.key("files").begin_array();
  for (auto const& each : copied.files_) {
    out.begin_object().key("name").value(each.name_).key("from").value(each.from_.string());
    out.key("bytes").value(each.bytes_).key("sha256").value(each.sha256_).end_object();
  }
  out.end_array();
  if (older != nullptr) {
    for (auto const removed : {true, false}) {
      out.key(removed ? "removed" : "kept").begin_array();
      for (auto const& each : *older) {
        if (each.removed_ != removed) {
          continue;
        }
        out.begin_object().key("folder").value(each.backup_.folder_.string());
        // An unfinished copy says neither.
        for (auto const& [name, text] : {std::pair{std::string_view{"version"}, std::string_view{each.backup_.version_}},
                                         std::pair{std::string_view{"made"}, std::string_view{each.backup_.made_}}}) {
          out.key(name);
          if (text.empty()) {
            out.null();
          } else {
            out.value(text);
          }
        }
        if (!removed) {
          out.key("reason").value(each.why_);
        }
        out.end_object();
      }
      out.end_array();
    }
  }
  out.end_object();
  return out.finish().value_or("{}");
}

} // namespace centurion::host::database_copy
