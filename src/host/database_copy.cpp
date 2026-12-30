module;

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

module centurion.host.database_copy;

import centurion.engine.crypto;
import centurion.engine.json;
import centurion.store;
import std;

namespace centurion::host::database_copy {
namespace {

namespace fs   = std::filesystem;
namespace json = centurion::engine::json;

constexpr auto engine_name   = std::string_view{"engine.db"};
constexpr auto store_name    = std::string_view{"store.db"};
constexpr auto manifest_name = std::string_view{"copy.json"};
constexpr auto copy_format   = std::string_view{"centurion.db-copy.v1"};
constexpr auto staging       = std::string_view{".restore-new"};
constexpr auto busy_wait     = std::chrono::seconds{10};
constexpr auto spare         = std::uint64_t{1} << 20U;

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

/// Writes a file or a folder's entries to the disk.
auto sync(fs::path const& path) -> std::expected<void, failure> {
  auto const open = descriptor{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (open.get() < 0 || ::fsync(open.get()) != 0) {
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
        ::fsync(open.get()) != 0) {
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

/// Checks a database that nothing writes. It is opened as unchangeable, so that no file is made beside it.
auto check_database(fs::path const& path) -> std::expected<void, failure> {
  auto uri = std::string{"file:"};
  for (auto const byte : path.string()) {
    if (byte == '%' || byte == '?' || byte == '#') {
      uri += std::format("%{:02X}", static_cast<unsigned>(byte));
    } else {
      uri += byte;
    }
  }
  uri += "?immutable=1";
  auto const wrong = [&](std::string_view words) {
    return fail(code::damaged, std::format("{} does not pass SQLite's check: {}", path.string(), words));
  };
  auto open = open_database(uri, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI);
  if (!open) {
    return wrong(open.error());
  }
  auto* statement = static_cast<sqlite3_stmt*>(nullptr);
  if (sqlite3_prepare_v2(open->get(), "PRAGMA integrity_check", -1, &statement, nullptr) != SQLITE_OK) {
    return wrong(sqlite3_errmsg(open->get()));
  }
  auto answer = std::string{};
  auto step   = sqlite3_step(statement);
  if (step == SQLITE_ROW) {
    auto const* text = sqlite3_column_text(statement, 0);
    answer           = text != nullptr ? reinterpret_cast<char const*>(text) : "";
    step             = sqlite3_step(statement);
  }
  sqlite3_finalize(statement);
  if (step != SQLITE_DONE || answer != "ok") {
    return wrong(answer.empty() ? std::string_view{sqlite3_errmsg(open->get())} : std::string_view{answer});
  }
  return {};
}

/// Copies the database at @p source into the new file @p target, with what is still in its write-ahead log.
auto backup(fs::path const& source, fs::path const& target) -> std::expected<void, failure> {
  auto const wrong = [&](std::string_view words) {
    return fail(code::failed, std::format("cannot copy {}: {}", source.string(), words));
  };
  auto from = open_database(source.string(), SQLITE_OPEN_READONLY);
  if (!from) {
    return wrong(from.error());
  }
  auto to = open_database(target.string(), SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_EXCLUSIVE);
  if (!to) {
    return wrong(to.error());
  }
  auto* const job = sqlite3_backup_init(to->get(), "main", from->get(), "main");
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
    return wrong(sqlite3_errstr(result != SQLITE_DONE ? result : finished));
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
      return fail(code::no_room, std::format("{} MB more are needed, and {} has {} MB free", ((bytes + spare) >> 20U) + 1,
                                             at.string(), free >> 20U));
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
  std::optional<descriptor> serve_;
  std::optional<descriptor> work_;
};

auto take_locks(selection const& files, caller_locks const& locks) -> std::expected<quiet, failure> {
  auto error = std::error_code{};
  fs::create_directories(files.named_.parent_path(), error);
  auto serve = lock_file(with_suffix(files.named_, ".serve.lock"), locks.serve_);
  if (!serve) {
    return std::unexpected(std::move(serve.error()));
  }
  auto work = lock_file(with_suffix(files.named_, ".centuriond.lock"), locks.work_);
  if (!work) {
    return std::unexpected(std::move(work.error()));
  }
  return quiet{.serve_ = std::move(*serve), .work_ = std::move(*work)};
}

auto both(selection const& files) -> std::array<std::pair<std::string_view, fs::path>, 2> {
  return {std::pair{engine_name, files.database_}, std::pair{store_name, files.store_}};
}

auto is_file(fs::path const& path) -> bool {
  auto error = std::error_code{};
  return fs::is_regular_file(path, error);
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

/// Writes a checked copy into the new folder @p to. The locks are the caller's concern.
auto write_copy(selection const& files, fs::path const& to, std::string_view of, std::string_view written_by, probes const& probe)
    -> std::expected<manifest, failure> {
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
  auto out = manifest{.folder_ = folder, .of_ = std::string{of}, .written_by_ = std::string{written_by}, .made_ = now_text()};
  auto const fill = [&]() -> std::expected<void, failure> {
    for (auto const& [name, source] : both(files)) {
      auto each = record{.name_ = std::string{name}, .from_ = source};
      if (is_file(source)) {
        auto const target = folder / name;
        if (auto copied = backup(source, target); !copied) {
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
      out.files_.push_back(std::move(each));
    }
    // Last: a folder without it is not a copy.
    if (auto written = write_file(folder / manifest_name, to_json(out) + "\n"); !written) {
      return written;
    }
    return sync(parent);
  };
  if (auto filled = fill(); !filled) {
    fs::remove_all(folder, error); // Made by this call.
    return std::unexpected(std::move(filled.error()));
  }
  return out;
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
  auto const root  = document->root();
  auto const of    = text_of(root, "of");
  auto const by    = text_of(root, "written_by");
  auto const made  = text_of(root, "made");
  auto const files = root.at_key("files");
  if (text_of(root, "format") != copy_format || !of || !by || !made || !files) {
    return wrong();
  }
  auto const list = files->get_array();
  if (!list || list->size() != 2) {
    return wrong();
  }
  auto out = manifest{.folder_ = folder, .of_ = *of, .written_by_ = *by, .made_ = *made};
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
auto usable(selection const& files, fs::path const& from, std::string_view for_version) -> std::expected<manifest, failure> {
  auto const folder = full_name(from);
  auto       owed   = unfinished(files.named_);
  if (!owed) {
    return std::unexpected(std::move(owed.error()));
  }
  if (*owed && folder != (**owed).from_ && folder != (**owed).set_aside_) {
    return fail(code::unfinished, advice(**owed));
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
  if (copied->of_ != for_version) {
    return fail(code::other_centurion,
                std::format("{} is a copy for Centurion {}, not for {}", folder.string(), copied->of_, for_version));
  }
  if (copied->files_[0].from_ != files.database_ || copied->files_[1].from_ != files.store_) {
    return fail(code::other_files,
                std::format("{} is a copy of {} and {}, and the files selected now are {} and {}", folder.string(),
                            copied->files_[0].from_.string(), copied->files_[1].from_.string(), files.database_.string(),
                            files.store_.string()));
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

auto code_name(code which) -> std::string_view {
  constexpr auto names = std::array<std::string_view, 10>{"busy",    "no_database", "exists",          "no_room",    "not_a_copy",
                                                          "damaged", "other_files", "other_centurion", "unfinished", "failed"};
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
  if (*engine_file == *store_file) {
    return fail(code::failed, std::format("the database and the store are one file, {}", engine_file->string()));
  }
  return selection{.database_ = std::move(*engine_file), .store_ = std::move(*store_file), .named_ = named};
}

auto copy(selection const& files, std::filesystem::path const& to, std::string_view of, std::string_view written_by,
          caller_locks const& locks, probes const& probe) -> std::expected<manifest, failure> {
  auto const held = take_locks(files, locks);
  if (!held) {
    return std::unexpected(held.error());
  }
  auto const owed = unfinished(files.named_);
  if (!owed) {
    return std::unexpected(owed.error());
  }
  if (*owed) {
    return fail(code::unfinished, advice(**owed));
  }
  return write_copy(files, to, of, written_by, probe);
}

auto check(selection const& files, std::filesystem::path const& from, std::string_view for_version, probes const& probe)
    -> std::expected<manifest, failure> {
  auto copied = usable(files, from, for_version);
  if (!copied) {
    return copied;
  }
  auto needs = staged_needs(files, *copied);
  // What stands is copied first; where is not said yet, so it is counted beside the copy.
  needs.emplace_back(copied->folder_.parent_path(), held_bytes(files.database_) + held_bytes(files.store_));
  if (auto enough = room(needs, probe); !enough) {
    return std::unexpected(std::move(enough.error()));
  }
  return copied;
}

auto restore(selection const& files, request const& asked, caller_locks const& locks, probes const& probe)
    -> std::expected<std::filesystem::path, failure> {
  auto const held = take_locks(files, locks);
  if (!held) {
    return std::unexpected(held.error());
  }
  auto const copied = usable(files, asked.from_, asked.for_);
  if (!copied) {
    return std::unexpected(copied.error());
  }
  if (auto free = absent(asked.keep_aside_); !free) {
    return std::unexpected(std::move(free.error()));
  }
  auto const standing = is_file(files.database_) || is_file(files.store_);
  auto       needs    = staged_needs(files, *copied);
  if (standing) {
    needs.emplace_back(fs::absolute(asked.keep_aside_).parent_path(), held_bytes(files.database_) + held_bytes(files.store_));
  }
  if (auto enough = room(needs, probe); !enough) {
    return std::unexpected(std::move(enough.error()));
  }
  auto owed = unfinished(files.named_);
  if (!owed) {
    return std::unexpected(owed.error());
  }
  auto aside = fs::path{};
  if (standing) {
    auto kept = write_copy(files, asked.keep_aside_, asked.standing_, asked.written_by_, probe);
    if (!kept) {
      return std::unexpected(std::move(kept.error()));
    }
    aside = full_name(kept->folder_);
  }
  auto const reached = [&](std::string_view step) { return !probe.reached_ || probe.reached_(step); };
  auto const stopped = [] { return fail(code::failed, "stopped"); };
  if (!reached("set-aside")) {
    return stopped();
  }

  auto       error  = std::error_code{};
  auto       staged = std::vector<fs::path>{};
  auto const drop   = [&] {
    for (auto const& each : staged) {
      fs::remove(each, error);
    }
  };
  for (auto at = std::size_t{0}; at < 2; ++at) {
    auto const [name, target] = both(files)[at];
    if (copied->files_[at].sha256_.empty()) {
      continue;
    }
    auto const beside = with_suffix(target, staging);
    fs::create_directories(target.parent_path(), error);
    staged.push_back(beside);
    fs::remove(beside, error); // Left by a restore that was stopped.
    auto copy_error = std::error_code{};
    fs::copy_file(copied->folder_ / name, beside, copy_error);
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
    *owed    = journal{.from_ = copied->folder_, .for_ = asked.for_, .set_aside_ = aside, .standing_ = asked.standing_};
    auto out = json::writer{};
    out.begin_object().key("format").value("centurion.db-restore-journal.v1");
    out.key("from").value((**owed).from_.string()).key("for").value((**owed).for_);
    out.key("set_aside").value((**owed).set_aside_.string()).key("standing").value((**owed).standing_).end_object();
    if (auto written = write_file(journal_file(files.named_), out.finish().value_or("")); !written) {
      drop();
      return std::unexpected(std::move(written.error()));
    }
  }
  auto const half = [&](std::string_view words) { return fail(code::unfinished, std::format("{}. {}", words, advice(**owed))); };
  if (!reached("journal")) {
    return half("stopped");
  }
  for (auto at = std::size_t{0}; at < 2; ++at) {
    auto const target = both(files)[at].second;
    // A write-ahead log of the file that goes would be read into the one that comes.
    for (auto const* suffix : {"-wal", "-shm"}) {
      auto gone = std::error_code{};
      fs::remove(with_suffix(target, suffix), gone);
      if (gone) {
        return half(std::format("cannot remove {}{}: {}", target.string(), suffix, gone.message()));
      }
    }
    auto moved = std::error_code{};
    if (copied->files_[at].sha256_.empty()) {
      fs::remove(target, moved);
    } else {
      fs::rename(with_suffix(target, staging), target, moved);
    }
    if (moved) {
      return half(std::format("cannot replace {}: {}", target.string(), moved.message()));
    }
    if (auto written = sync(target.parent_path()); !written) {
      return half(written.error().message_);
    }
    if (!reached("replaced")) {
      return half("stopped");
    }
  }
  auto gone = std::error_code{};
  fs::remove(journal_file(files.named_), gone);
  if (gone) {
    return half(std::format("cannot remove {}: {}", journal_file(files.named_).string(), gone.message()));
  }
  if (auto written = sync(files.named_.parent_path()); !written) {
    return std::unexpected(std::move(written.error()));
  }
  return aside;
}

auto journal_file(std::filesystem::path const& database) -> std::filesystem::path {
  return with_suffix(database, ".restore.json");
}

auto unfinished(std::filesystem::path const& database) -> std::expected<std::optional<journal>, failure> {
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
  return journal{.from_ = *from, .for_ = *for_name, .set_aside_ = *set_aside, .standing_ = *standing};
}

auto advice(journal const& owed) -> std::string {
  auto out = std::format("A restore is unfinished, and the database and the store may be of different times. Finish it with "
                         "`db restore --from {} --for {} --standing {} --keep-aside <new folder>`",
                         owed.from_.string(), owed.for_, owed.standing_);
  if (!owed.set_aside_.empty()) {
    out += std::format(", or undo it with `db restore --from {} --for {} --standing {} --keep-aside <new folder>`",
                       owed.set_aside_.string(), owed.standing_, owed.standing_);
  }
  return out;
}

auto to_json(manifest const& copied) -> std::string {
  auto out = json::writer{};
  out.begin_object().key("format").value(copy_format).key("folder").value(copied.folder_.string());
  out.key("of").value(copied.of_).key("written_by").value(copied.written_by_).key("made").value(copied.made_);
  out.key("files").begin_array();
  for (auto const& each : copied.files_) {
    out.begin_object().key("name").value(each.name_).key("from").value(each.from_.string());
    out.key("bytes").value(each.bytes_).key("sha256").value(each.sha256_).end_object();
  }
  out.end_array().end_object();
  return out.finish().value_or("{}");
}

} // namespace centurion::host::database_copy
