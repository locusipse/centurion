/// @file
/// @brief The definitions of `centurion.host.installed_bundles`.
module;

#include <fcntl.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.host.installed_bundles;

import std;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host.database_copy;
import centurion.host.tool_changes;

namespace centurion::host::installed_bundles {

namespace {

namespace fs    = std::filesystem;
namespace json  = centurion::engine::json;
namespace store = centurion::engine::store;

constexpr auto folder_prefix = std::string_view{"centurion-check."};
constexpr auto held_name     = std::string_view{"owner"};
// Every file a folder of this kind may hold, for the handler, which cannot list it: the copy, what SQLite and the engine
// make beside a database they open, and the marks of the folder's owner.
constexpr auto held_files = std::array<std::string_view, 9>{
    "engine.db", "engine.db-wal", "engine.db-shm", "engine.db-journal", "engine.db.serve.lock", "engine.db.centuriond.lock",
    ".git",      "owner.new",     held_name};

// What a signal removes: written before the handlers are set, and only read by them.
constexpr auto                                            ending = std::array<int, 3>{SIGINT, SIGTERM, SIGHUP};
std::array<std::array<char, 1024>, held_files.size() + 1> removed_on_signal{};
std::array<struct sigaction, ending.size()>               before_signal{};

// Only calls that a signal handler may make.
extern "C" void remove_and_end(int number) {
  for (auto i = std::size_t{0}; i < held_files.size(); ++i) {
    ::unlink(removed_on_signal[i].data());
  }
  ::rmdir(removed_on_signal.back().data());
  for (auto i = std::size_t{0}; i < ending.size(); ++i) {
    ::sigaction(ending[i], &before_signal[i], nullptr);
  }
  ::raise(number);
}

// Removes all a folder holds, its owner's mark last: one that is left half removed is still found by a later check. What
// cannot be removed leaves the mark.
void remove_folder(fs::path const& folder) {
  auto error = std::error_code{};
  auto held  = std::vector<fs::path>{};
  for (auto entry = fs::directory_iterator{folder, error}; !error && entry != fs::directory_iterator{}; entry.increment(error)) {
    if (entry->path().filename() != held_name) {
      held.push_back(entry->path());
    }
  }
  for (auto const& each : held) {
    if (!error) {
      fs::remove_all(each, error);
    }
  }
  if (!error) {
    ::unlink((folder / held_name).c_str());
    ::rmdir(folder.c_str());
  }
}

// A folder is left over when it is this user's and nothing holds its `owner`. That file appears only already held, so a
// folder without it may be one that is being made, and is left alone.
void remove_leftovers(fs::path const& parent) {
  auto error = std::error_code{};
  auto found = std::vector<fs::path>{};
  for (auto entry = fs::directory_iterator{parent, error}; !error && entry != fs::directory_iterator{}; entry.increment(error)) {
    if (entry->path().filename().string().starts_with(folder_prefix)) {
      found.push_back(entry->path());
    }
  }
  for (auto const& folder : found) {
    struct stat status{};
    if (::lstat(folder.c_str(), &status) != 0 || !S_ISDIR(status.st_mode) || status.st_uid != ::getuid()) {
      continue;
    }
    auto const lock = ::open((folder / held_name).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (lock < 0) {
      continue;
    }
    // Anything but a file, such as a pipe, is not a mark of ours.
    struct stat mark{};
    if (::fstat(lock, &mark) == 0 && S_ISREG(mark.st_mode) && ::flock(lock, LOCK_EX | LOCK_NB) == 0) {
      remove_folder(folder);
    }
    ::close(lock);
  }
}

// The newest migration the copy records, or zero.
auto schema_of(fs::path const& file) -> std::int64_t {
  auto* open    = static_cast<sqlite3*>(nullptr);
  auto  version = std::int64_t{0};
  if (sqlite3_open_v2(file.c_str(), &open, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK) {
    auto* query = static_cast<sqlite3_stmt*>(nullptr);
    if (sqlite3_prepare_v2(open, "SELECT max(version) FROM _engine_migrations", -1, &query, nullptr) == SQLITE_OK &&
        sqlite3_step(query) == SQLITE_ROW) {
      version = sqlite3_column_int64(query, 0);
    }
    sqlite3_finalize(query);
  }
  sqlite3_close(open);
  return version;
}

auto status_name(store::run_status status) -> std::string_view {
  using enum store::run_status;
  switch (status) {
  case pending:
    return "pending";
  case runnable:
    return "runnable";
  case running:
    return "running";
  case waiting_activity:
    return "waiting_activity";
  case waiting_retry:
    return "waiting_retry";
  case waiting_user:
    return "waiting_user";
  case paused:
    return "paused";
  case suspended:
    return "suspended";
  case waiting_children:
    return "waiting_children";
  case waiting_timer:
    return "waiting_timer";
  case waiting_signal:
    return "waiting_signal";
  case completed:
  case failed:
  case cancelled:
  case nondeterministic:
    break;
  }
  return "ended";
}

auto entry_of(std::string_view manifest) -> std::string {
  if (auto const document = json::document::parse(manifest)) {
    if (auto const member = document->root().at_key("entry")) {
      if (auto const text = member->get<std::string_view>(); text && !text->empty()) {
        return fs::path{*text}.lexically_normal().generic_string();
      }
    }
  }
  return "main.lua";
}

// A release before manifests stored none. What an earlier form says of the bundle is made from what it did store: the
// entry's file name it did not, and children that form had no place for.
auto manifest_of(store::workflow_bundle const& found, store::workflow_definition const& definition) -> std::string {
  auto out = json::writer{};
  out.begin_object().key("schema_version").value(std::int64_t{1}).key("name").value(found.identity_.name_);
  out.key("version").value(found.identity_.version_).key("entry").value("main.lua");
  out.key("engine_version").value(definition.engine_version_).key("grants").begin_array();
  for (auto const& grant : found.identity_.grants_) {
    out.begin_object().key("capability").value(grant.capability_).end_object();
  }
  out.end_array().end_object();
  return out.finish().value_or(std::string{});
}

auto bundle_of(store::workflow_bundle const& found, store::workflow_definition const& definition, std::string state) -> bundle {
  auto out = bundle{.name_     = found.identity_.name_,
                    .version_  = found.identity_.version_,
                    .state_    = std::move(state),
                    .digest_   = engine::runtime::installed_content_sha256(definition, found.identity_.manifest_json_),
                    .manifest_ = found.identity_.manifest_json_,
                    .files_    = {},
                    .library_  = {}};
  if (out.manifest_.empty()) {
    out.stored_manifest_ = false;
    out.manifest_        = manifest_of(found, definition);
  }
  out.files_.push_back({.path_ = entry_of(out.manifest_), .text_ = definition.source_});
  for (auto const& module : definition.modules_) {
    if (module.name_ == "centurion.workflow") {
      out.library_ = module.source_;
    } else if (!module.name_.starts_with("centurion.")) {
      auto path = module.name_;
      std::ranges::replace(path, '.', '/');
      out.files_.push_back({.path_ = path + ".lua", .text_ = module.source_});
    }
  }
  return out;
}

auto state_name(store::bundle_admission_state state) -> std::string {
  switch (state) {
  case store::bundle_admission_state::installed:
    return "installed";
  case store::bundle_admission_state::published:
    return "published";
  case store::bundle_admission_state::retired:
    break;
  }
  return "retired";
}

// Every bundle of the copy, whoever may start it, in the order they were installed. The engine lists bundles by name for one
// principal and pages them by id, which can leave one out.
auto bundle_ids(fs::path const& file) -> std::expected<std::vector<std::string>, std::string> {
  auto* open  = static_cast<sqlite3*>(nullptr);
  auto  out   = std::vector<std::string>{};
  auto  whole = false;
  if (sqlite3_open_v2(file.c_str(), &open, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK) {
    auto* query = static_cast<sqlite3_stmt*>(nullptr);
    if (sqlite3_prepare_v2(open, "SELECT id FROM workflow_bundles ORDER BY id", -1, &query, nullptr) == SQLITE_OK) {
      auto step = sqlite3_step(query);
      for (; step == SQLITE_ROW; step = sqlite3_step(query)) {
        auto const* text = sqlite3_column_text(query, 0);
        out.emplace_back(text == nullptr ? "" : reinterpret_cast<char const*>(text));
      }
      whole = step == SQLITE_DONE;
    }
    sqlite3_finalize(query);
  }
  sqlite3_close(open);
  if (!whole) {
    return std::unexpected("its bundles cannot be listed");
  }
  return out;
}

// Reads the copy; an error says what could not be read, and nothing is listed then.
auto listed(store::database& database, std::span<std::string const> ids) -> std::expected<std::vector<bundle>, std::string> {
  auto const bundles   = store::bundle_repository{database};
  auto const workflows = store::workflow_repository{database};
  auto       out       = std::vector<bundle>{};
  // The bundles that start each definition.
  auto at = std::multimap<std::string, std::size_t, std::less<>>{};
  for (auto const& id : ids) {
    auto const found = bundles.find_by_id(id);
    if (!found || !*found) {
      return std::unexpected(std::format("the bundle {} cannot be read", id));
    }
    auto const state = bundles.admission_state(id);
    if (!state || !*state) {
      return std::unexpected(std::format("the state of {} cannot be read", (**found).qualified_name_));
    }
    auto const definition = workflows.definition((**found).definition_id_);
    if (!definition || !*definition) {
      return std::unexpected(std::format("the definition of {} cannot be read", (**found).qualified_name_));
    }
    at.emplace((**found).definition_id_, out.size());
    out.push_back(bundle_of(**found, **definition, state_name(**state)));
  }
  auto const runs = workflows.non_terminal_runs();
  if (!runs) {
    return std::unexpected(std::string{runs.error().message()});
  }
  for (auto const& run : *runs) {
    auto const [first, last] = at.equal_range(run.definition_id_);
    for (auto each = first; each != last; ++each) {
      out[each->second].waiting_.push_back({.run_ = run.id_, .status_ = std::string{status_name(run.status_)}});
    }
  }
  // A retired bundle admits no run: it matters only while one waits.
  std::erase_if(out, [](bundle const& each) { return each.state_ == "retired" && each.waiting_.empty(); });
  std::ranges::sort(out, [](bundle const& left, bundle const& right) {
    return std::tie(left.name_, left.version_) < std::tie(right.name_, right.version_);
  });
  return out;
}

} // namespace

private_folder::private_folder() {
  auto error  = std::error_code{};
  auto parent = fs::temp_directory_path(error);
  if (error) {
    return;
  }
  remove_leftovers(parent);
  auto name = (parent / (std::string{folder_prefix} + "XXXXXX")).string();
  if (::mkdtemp(name.data()) == nullptr) {
    return;
  }
  _path = name;
  for (auto i = std::size_t{0}; i <= held_files.size(); ++i) {
    auto const text = i < held_files.size() ? (_path / held_files[i]).string() : _path.string();
    if (text.size() < removed_on_signal[i].size()) {
      *std::ranges::copy(text, removed_on_signal[i].begin()).out = '\0';
    }
  }
  auto const made = _path / "owner.new";
  _lock           = ::open(made.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
  if (_lock >= 0 && ::flock(_lock, LOCK_EX | LOCK_NB) == 0) {
    fs::rename(made, _path / held_name, error);
  }
  for (auto i = std::size_t{0}; i < ending.size(); ++i) {
    struct sigaction action{};
    action.sa_handler = remove_and_end;
    sigemptyset(&action.sa_mask);
    ::sigaction(ending[i], nullptr, &before_signal[i]);
    if (before_signal[i].sa_handler != SIG_IGN) {
      ::sigaction(ending[i], &action, nullptr);
    }
  }
}

private_folder::~private_folder() {
  if (_path.empty()) {
    return;
  }
  remove_folder(_path);
  for (auto i = std::size_t{0}; i < ending.size(); ++i) {
    ::sigaction(ending[i], &before_signal[i], nullptr);
  }
  if (_lock >= 0) {
    ::close(_lock);
  }
}

auto read(std::filesystem::path const& database) -> inventory {
  auto       out      = inventory{.database_ = database.string(), .why_ = {}, .bundles_ = {}};
  auto const not_read = [&](std::string why) {
    out.why_ = std::move(why);
    return std::move(out);
  };
  auto const files = database_copy::select(database);
  if (!files) {
    return not_read(files.error().message_);
  }
  auto       error   = std::error_code{};
  auto const present = fs::exists(files->database_, error);
  if (error) {
    return not_read(std::format("{} cannot be looked at: {}", files->database_.string(), error.message()));
  }
  if (!present) {
    out.outcome_ = outcome::no_database;
    return out;
  }
  auto const folder = private_folder{};
  if (folder.path().empty()) {
    return not_read("no folder for a copy of the database can be made");
  }
  auto const copy = folder.path() / "engine.db";
  if (auto const taken = database_copy::snapshot(files->database_, copy); !taken) {
    return not_read(taken.error().message_);
  }
  auto const before = schema_of(copy);
  if (before == 0) {
    return not_read(std::format("{} is not a database of Centurion", files->database_.string()));
  }
  auto opened = store::database::open({.path_ = copy, .create_ = false});
  if (!opened) {
    return not_read(std::string{opened.error().message()});
  }
  if (auto const migrated = store::migrate(*opened); !migrated) {
    return not_read(std::format("this program cannot read it, as when a newer one has used it: {}", migrated.error().message()));
  }
  out.older_     = before < schema_of(copy);
  auto const ids = bundle_ids(copy);
  if (!ids) {
    return not_read(ids.error());
  }
  auto found = listed(*opened, *ids);
  if (!found) {
    return not_read(std::move(found.error()));
  }
  out.bundles_ = std::move(*found);
  out.outcome_ = outcome::read;
  return out;
}

} // namespace centurion::host::installed_bundles
