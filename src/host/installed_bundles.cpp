/// @file
/// @brief The definitions of `centurion.host.installed_bundles`.
module;

#include <sqlite3.h>
#include <stdlib.h>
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

// A folder of this process's own, removed with its scope: the copy holds what the database holds.
class private_folder {
  fs::path _path;

public:
  private_folder() {
    auto error = std::error_code{};
    auto name  = (fs::temp_directory_path(error) / "centurion-check.XXXXXX").string();
    if (!error && ::mkdtemp(name.data()) != nullptr) {
      _path = name;
    }
  }
  private_folder(private_folder const&)                    = delete;
  auto operator=(private_folder const&) -> private_folder& = delete;
  ~private_folder() {
    if (!_path.empty()) {
      auto ignored = std::error_code{};
      fs::remove_all(_path, ignored);
    }
  }
  [[nodiscard]] auto path() const -> fs::path const& {
    return _path;
  }
};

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

auto bundle_of(store::workflow_bundle const& found, store::workflow_definition const& definition, std::string state) -> bundle {
  auto out = bundle{.name_     = found.identity_.name_,
                    .version_  = found.identity_.version_,
                    .state_    = std::move(state),
                    .digest_   = engine::runtime::installed_content_sha256(definition, found.identity_.manifest_json_),
                    .manifest_ = found.identity_.manifest_json_,
                    .files_    = {},
                    .library_  = {}};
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
