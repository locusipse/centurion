module;

#include <fcntl.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>

module centurion.host.database_rejoin;

import std;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.database_copy;
import centurion.store;

namespace centurion::host::database_rejoin {
namespace {

namespace copies = database_copy;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;

constexpr auto report_format = std::string_view{"centurion.db-rejoin.v1"};
constexpr auto named_in_full = std::size_t{20};
constexpr auto busy_wait_ms  = 10'000;

auto fail(copies::code which, std::string message) -> std::unexpected<copies::failure> {
  return std::unexpected(copies::failure{.code_ = which, .message_ = std::move(message)});
}

auto with_suffix(fs::path const& path, std::string_view suffix) -> fs::path {
  auto out = path;
  out += suffix;
  return out;
}

auto there_is(fs::path const& path) -> bool {
  auto error = std::error_code{};
  return fs::exists(fs::symlink_status(path, error));
}

/// Whether someone holds the lock file at @p path. Nothing is written or made.
auto lock_held(fs::path const& path) -> bool {
  auto const open = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (open < 0) {
    return errno != ENOENT; // One that cannot be looked at may be held.
  }
  auto const held = ::flock(open, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
  ::close(open);
  return held;
}

/// Whether a daemon or a run without one holds @p database, under its own name or that of the file it leads to. A lock
/// whose descriptor the caller passed is the caller's own.
auto held(fs::path const& database, copies::caller_locks const& locks = {}) -> bool {
  auto       error = std::error_code{};
  auto const real  = fs::canonical(database, error);
  auto       out   = false;
  for (auto const& [suffix, passed] :
       {std::pair{std::string_view{".serve.lock"}, locks.serve_}, std::pair{std::string_view{".centuriond.lock"}, locks.work_}}) {
    if (passed) {
      continue;
    }
    out = out || lock_held(with_suffix(database, suffix)) || (!error && lock_held(with_suffix(real, suffix)));
  }
  return out;
}

/// The signal that arrived while a database was being read.
std::atomic<int> arrived{0};
static_assert(std::atomic<int>::is_always_lock_free);

/// Puts off an interrupt and a request to end while this lives, so that a private copy of a database is removed before the
/// process goes; the signal is then raised again. A second one ends the process at once, copy or not: a read of a large
/// database or a disk that hangs is not waited for. One that is ignored stays ignored.
class deferred_signals {
  static constexpr auto             signals = std::array{SIGINT, SIGTERM, SIGHUP};
  std::array<struct ::sigaction, 3> _before{};
  std::array<bool, 3>               _taken{};

public:
  deferred_signals() {
    arrived = 0;
    for (auto at = std::size_t{0}; at < signals.size(); ++at) {
      struct ::sigaction mine{};
      mine.sa_handler = [](int which) {
        if (arrived.exchange(which) != 0) {
          struct ::sigaction plain{};
          plain.sa_handler = SIG_DFL;
          sigemptyset(&plain.sa_mask);
          ::sigaction(which, &plain, nullptr);
          static_cast<void>(::raise(which));
        }
      };
      mine.sa_flags = SA_RESTART;
      sigemptyset(&mine.sa_mask);
      _taken[at] = ::sigaction(signals[at], nullptr, &_before[at]) == 0 && _before[at].sa_handler != SIG_IGN &&
                   ::sigaction(signals[at], &mine, nullptr) == 0;
    }
  }
  deferred_signals(deferred_signals const&)                    = delete;
  auto operator=(deferred_signals const&) -> deferred_signals& = delete;
  ~deferred_signals() {
    for (auto at = std::size_t{0}; at < signals.size(); ++at) {
      if (_taken[at]) {
        ::sigaction(signals[at], &_before[at], nullptr);
      }
    }
    if (auto const which = arrived.load(); which != 0) {
      static_cast<void>(::raise(which));
    }
  }
};

struct close_database {
  auto operator()(sqlite3* open) const noexcept -> void {
    sqlite3_close(open);
  }
};

/// A database opened to be read, with the private copy it may be read from, removed with it.
class source {
  fs::path                                 _copy;
  std::unique_ptr<sqlite3, close_database> _open;

public:
  source() = default;
  source(source&& other) noexcept : _copy(std::exchange(other._copy, fs::path{})), _open(std::move(other._open)) {
  }
  source(source const&)                    = delete;
  auto operator=(source const&) -> source& = delete;
  auto operator=(source&&) -> source&      = delete;
  ~source() {
    _open.reset();
    if (!_copy.empty()) {
      auto ignored = std::error_code{};
      fs::remove_all(_copy, ignored);
    }
  }

  /// Opens @p path changing nothing beside it: one with no log or journal as unchangeable; one a daemon holds, which has
  /// its log's index already, for reading; any other as a private copy, so that no file appears or changes beside it.
  static auto of(fs::path const& path, bool served) -> std::expected<source, std::string> {
    auto       error = std::error_code{};
    auto const real  = fs::canonical(path, error);
    auto       out   = source{};
    if (error) {
      return std::unexpected(error.message());
    }
    auto const beside  = [&](std::string_view suffix) { return with_suffix(real, suffix); };
    auto const journal = there_is(beside("-journal"));
    auto const log     = there_is(beside("-wal"));
    auto       name    = std::string{};
    auto       flags   = SQLITE_OPEN_READONLY;
    if (!log && !journal) {
      name = "file:";
      for (auto const byte : real.string()) {
        if (byte == '%' || byte == '?' || byte == '#') {
          name += std::format("%{:02X}", static_cast<unsigned>(byte));
        } else {
          name += byte;
        }
      }
      name += "?immutable=1";
      flags |= SQLITE_OPEN_URI;
    } else if (served && log && there_is(beside("-shm"))) {
      name = real.string();
    } else {
      auto const temporary = fs::temp_directory_path(error);
      if (error) {
        return std::unexpected(std::format("the folder for temporary files, which TMPDIR names, cannot be used for the copy "
                                           "it is read from: {}",
                                           error.message()));
      }
      auto pattern = (temporary / "centurion-rejoin-XXXXXX").string();
      if (::mkdtemp(pattern.data()) == nullptr) {
        return std::unexpected(std::format("no folder for a copy to read: {}", std::system_category().message(errno)));
      }
      out._copy         = pattern;
      auto const copied = out._copy / "database";
      for (auto const suffix : {std::string_view{}, std::string_view{"-wal"}, std::string_view{"-journal"}}) {
        if (arrived.load() != 0) {
          return std::unexpected(std::string{"interrupted"});
        }
        if (suffix.empty() || there_is(beside(suffix))) {
          if (!fs::copy_file(beside(suffix), with_suffix(copied, suffix), error) || error) {
            return std::unexpected(std::format("cannot copy it to read it: {}", error.message()));
          }
        }
      }
      name  = copied.string();
      flags = SQLITE_OPEN_READWRITE; // the copy's log is read into it
    }
    auto* raw    = static_cast<sqlite3*>(nullptr);
    auto  result = sqlite3_open_v2(name.c_str(), &raw, flags, nullptr);
    out._open.reset(raw);
    if (result != SQLITE_OK) {
      return std::unexpected(std::string{raw != nullptr ? sqlite3_errmsg(raw) : sqlite3_errstr(result)});
    }
    sqlite3_busy_timeout(raw, busy_wait_ms);
    sqlite3_progress_handler(raw, 1000, [](void*) -> int { return arrived.load() != 0 ? 1 : 0; }, nullptr);
    return out;
  }

  /// Every row of @p sql, each column as text.
  [[nodiscard]] auto rows(std::string_view sql) const -> std::expected<std::vector<std::vector<std::string>>, std::string> {
    auto* statement = static_cast<sqlite3_stmt*>(nullptr);
    if (sqlite3_prepare_v2(_open.get(), sql.data(), static_cast<int>(sql.size()), &statement, nullptr) != SQLITE_OK) {
      return std::unexpected(std::string{sqlite3_errmsg(_open.get())});
    }
    auto out    = std::vector<std::vector<std::string>>{};
    auto result = sqlite3_step(statement);
    for (; result == SQLITE_ROW; result = sqlite3_step(statement)) {
      auto& row = out.emplace_back();
      for (auto at = 0; at < sqlite3_column_count(statement); ++at) {
        auto const* text = sqlite3_column_text(statement, at);
        row.emplace_back(text == nullptr ? "" : reinterpret_cast<char const*>(text));
      }
    }
    sqlite3_finalize(statement);
    if (result != SQLITE_DONE) {
      return std::unexpected(std::string{sqlite3_errmsg(_open.get())});
    }
    return out;
  }

  [[nodiscard]] auto has_table(std::string_view table) const -> std::expected<bool, std::string> {
    auto const found = rows(std::format("select 1 from sqlite_master where type = 'table' and name = '{}'", table));
    if (!found) {
      return std::unexpected(found.error());
    }
    return !found->empty();
  }
};

/// How often a database is read again that changed while it was read, as one that a daemon serves may.
constexpr auto reads = 3;

/// Every run of the engine database at @p path, of every principal, by its id, as the engine lists them. It reads a
/// released schema without migrating and makes nothing beside the file.
auto runs_of(fs::path const& path) -> std::expected<std::map<std::string, run>, engine::store::error> {
  auto listed = engine::store::runs_in_file(path);
  for (auto read = 1; read < reads && !listed && listed.error().code() == engine::store::error_code::conflict; ++read) {
    listed = engine::store::runs_in_file(path);
  }
  if (!listed) {
    return std::unexpected(std::move(listed.error()));
  }
  auto out = std::map<std::string, run>{};
  for (auto& each : *listed) {
    auto principal = each.principals_.empty() ? std::string{} : std::move(each.principals_.front());
    out.emplace(each.id_, run{.id_        = each.id_,
                              .root_      = std::move(each.root_run_id_),
                              .workflow_  = std::move(each.workflow_),
                              .version_   = each.version_,
                              .state_     = std::move(each.status_name_),
                              .principal_ = std::move(principal)});
  }
  for (auto& [id, each] : out) {
    if (auto const root = out.find(each.root_); each.principal_.empty() && root != out.end()) {
      each.principal_ = root->second.principal_;
    }
  }
  return out;
}

/// Why @p path could not be listed, for a person.
auto words_of(engine::store::error const& why, fs::path const& path) -> std::string {
  switch (why.code()) {
  case engine::store::error_code::missing_migration:
    return "a newer Centurion wrote it; use that one";
  case engine::store::error_code::conflict:
    return "it changed while it was read; stop what writes it, and try again";
  default:
    break;
  }
  auto       words = std::string{why.message()};
  auto const lead  = std::format("cannot list the runs of {}: ", path.string());
  return words.starts_with(lead) ? words.substr(lead.size()) : words;
}

auto ended(std::string_view state) -> bool {
  return state == "completed" || state == "failed" || state == "cancelled" || state == "nondeterministic";
}

/// The runs the rows of a store name: every `run_id` and `root_run_id` of every table.
auto named_runs(source const& store) -> std::expected<std::set<std::string>, std::string> {
  auto const columns = store.rows("select m.name, c.name from sqlite_master m join pragma_table_info(m.name) c "
                                  "where m.type = 'table' and c.name in ('run_id', 'root_run_id')");
  if (!columns) {
    return std::unexpected(columns.error());
  }
  auto out = std::set<std::string>{};
  for (auto const& each : *columns) {
    auto const found =
        store.rows(std::format("select distinct \"{1}\" from \"{0}\" where \"{1}\" is not null", each[0], each[1]));
    if (!found) {
      return std::unexpected(found.error());
    }
    for (auto const& row : *found) {
      out.insert(row[0]);
    }
  }
  return out;
}

auto remembered_by(source const& store) -> std::expected<std::string, std::string> {
  auto const there = store.has_table("store_identity");
  if (!there) {
    return std::unexpected(there.error());
  }
  if (!*there) {
    return std::string{};
  }
  auto const found = store.rows("select engine_database from store_identity where id = 1");
  if (!found) {
    return std::unexpected(found.error());
  }
  return found->empty() ? std::string{} : found->front().front();
}

/// Who owns a run, as it is said: nobody the database names is `unknown`.
auto owner_of(run const& each) -> std::string_view {
  return each.principal_.empty() ? std::string_view{"unknown"} : std::string_view{each.principal_};
}

auto shell_word(std::string_view text) -> std::string {
  if (text.find_first_of(" \t\n'\"\\$`;&|<>()*?[]{}#~!") == std::string_view::npos) {
    return std::string{text};
  }
  auto out = std::string{"'"};
  for (auto const byte : text) {
    if (byte == '\'') {
      out += "'\\''";
    } else {
      out += byte;
    }
  }
  return out + "'";
}

/// The command that cancels the run @p each in @p database.
auto cancel_of(std::string_view database, run const& each, std::string_view id, std::string_view how) -> std::string {
  auto const who = each.principal_.empty() ? std::string{} : std::format("--principal {} ", shell_word(each.principal_));
  return std::format("centurion --database {} {}{}run cancel {}", shell_word(database), who, how, id);
}

auto shared_words(report const& found) -> std::string {
  auto out   = std::format("{} unfinished here {} also in {}, so a run could be worked on in both:",
                           found.shared_.size() == 1 ? std::string{"a run"} : std::format("{} runs", found.shared_.size()),
                           found.shared_.size() == 1 ? "is" : "are", found.remembered_);
  auto here  = std::string{};
  auto trees = std::set<std::string>{};
  for (auto at = std::size_t{0}; at < found.shared_.size(); ++at) {
    auto const& each = found.shared_[at];
    if (at < named_in_full) {
      out +=
          std::format("\n  {}  {}@{}  principal {}  {} here, {} there", each.here_.id_, each.here_.workflow_, each.here_.version_,
                      each.here_.principal_.empty() ? "unknown" : each.here_.principal_, each.here_.state_, each.there_);
    }
    // Cancelling a tree's root ends its children.
    auto const root = std::ranges::find(found.unfinished_, each.here_.root_, &run::id_);
    auto const id   = root == found.unfinished_.end() ? each.here_.id_ : each.here_.root_;
    if (!trees.insert(id).second || trees.size() > named_in_full) {
      continue;
    }
    // Whoever may end the run that is named.
    auto const& owner = root == found.unfinished_.end() ? each.here_ : *root;
    here += "\n  " + cancel_of(found.database_, owner, id, "--daemon never ");
  }
  if (found.shared_.size() > named_in_full) {
    out += std::format("\n  and {} more: `db rejoin --check --json` lists all", found.shared_.size() - named_in_full);
  }
  // The way out needs nothing in the old home, and no command is printed for it: this program would bring its database
  // up to date, and the Centurion of that home could no longer open it.
  out += "\nFor each run that is to go on in the old home, or has ended there, cancel it here:" + here;
  out += "\nTo finish a run in the old home instead, do it there with the Centurion of that home, not this one; then cancel "
         "it here.";
  out += "\nIf this is a copy of a home still in use: finish the runs in the old home, with its Centurion, and copy it "
         "again; copy a home only after its daemon has stopped, with every file beside the database.";
  return out;
}

auto refuse(report& found, std::string code, std::string message) -> void {
  found.would_   = "refused";
  found.refusal_ = refusal{.code_ = std::move(code), .message_ = std::move(message)};
}

/// Whether the store is `<stem>-store.db` beside the database, both by their real paths.
auto beside(copies::selection const& files) -> bool {
  auto       error    = std::error_code{};
  auto const database = fs::canonical(files.database_, error);
  auto const expected = error ? std::nullopt : store::location(database, "");
  if (!expected) {
    return false;
  }
  auto const chosen = fs::canonical(files.store_, error);
  return !error && chosen == *expected;
}

/// What to do about a store that is not the one beside the database. The store is put there before the variable that
/// names it is unset: without one the command finds nothing to refuse.
auto advice(copies::selection const& files) -> std::string {
  auto       error    = std::error_code{};
  auto const database = fs::canonical(files.database_, error);
  auto const own      = store::location(error ? files.database_ : database, "");
  if (!own) {
    return "Name the database by its own path";
  }
  auto const* named = std::getenv("CENTURION_STORE");
  auto const  unset = named != nullptr && *named != '\0' ? std::string_view{"unset CENTURION_STORE and "} : std::string_view{};
  auto const  link  = fs::is_symlink(*own, error);
  auto const  again = std::format("{}run `centurion --database {} db rejoin`", unset, shell_word(database.string()));
  if (!link && there_is(*own)) {
    return std::format("There is a store at {} already: {}", own->string(), again);
  }
  auto words = link ? std::format("{} is a link to {}: ", own->string(), fs::read_symlink(*own, error).string()) : std::string{};
  words += std::format("{} a copy of the store at {}, with nothing using either home:", words.empty() ? "First put" : "first put",
                       own->string());
  auto remove = std::string{};
  auto copy   = std::string{};
  for (auto const suffix : {std::string_view{}, std::string_view{"-wal"}, std::string_view{"-journal"}}) {
    auto const from = with_suffix(files.store_, suffix);
    auto const to   = with_suffix(*own, suffix);
    if (there_is(to)) {
      remove += " " + shell_word(to.string());
    }
    if (suffix.empty() || there_is(from)) {
      copy += std::format("\n  cp {} {}", shell_word(from.string()), shell_word(to.string()));
    }
  }
  if (!remove.empty()) {
    words += "\n  rm" + remove;
  }
  return words + copy + "\nthen " + again;
}

/// The store beside the database, where it is a file of its own that already names this database: a command that wrote
/// while no variable named the other store leaves one. A rejoin of it has nothing to do, whatever it shares.
auto store_already_ours(copies::selection const& files) -> std::optional<fs::path> {
  auto       error    = std::error_code{};
  auto const database = fs::canonical(files.database_, error);
  auto const own      = error ? std::nullopt : store::location(database, "");
  if (!own || fs::is_symlink(*own, error) || !there_is(*own)) {
    return std::nullopt;
  }
  auto const open  = source::of(*own, false);
  auto const named = open ? remembered_by(*open) : std::unexpected(open.error());
  if (!named || !fs::equivalent(fs::path{*named}, database, error) || error) {
    return std::nullopt;
  }
  return *own;
}

/// Compares with the database the store names, which is not this one. Sets the refusal where there is one.
auto compare(report& found, copies::selection const& files, std::set<std::string> const& named,
             std::map<std::string, run> const& mine) -> void {
  auto const    old   = fs::path{found.remembered_};
  auto          error = std::error_code{};
  struct ::stat entry{};
  auto          there = false;
  if (found.remembered_ != ":memory:" && !found.remembered_.starts_with("file:")) {
    if (::stat(old.c_str(), &entry) == 0) {
      there = true;
    } else if (errno != ENOENT || there_is(old)) {
      refuse(found, "old_unreadable",
             std::format("the store belongs to {}, and what is there cannot be looked at; make it readable, or remove it if it "
                         "is not a database",
                         found.remembered_));
    }
  }
  auto const same = there && fs::equivalent(old, files.database_, error);
  found.compared_ = there;
  if (same) {
    found.at_remembered_ = "engine_database";
  } else if (!there && !found.refusal_) {
    found.at_remembered_ = "nothing";
  }
  if (there && !same) {
    if (!S_ISREG(entry.st_mode)) {
      found.compared_ = false;
      refuse(found, "old_unreadable",
             std::format("{} at {}, where the database was; move or remove it",
                         S_ISDIR(entry.st_mode) ? "there is a folder" : "what is there is not a file", found.remembered_));
    } else {
      found.old_held_   = held(old);
      auto const theirs = runs_of(old);
      if (!theirs && theirs.error().code() == engine::store::error_code::not_engine_database) {
        // It holds no runs, so there is none to compare with.
        found.at_remembered_ = "not_engine_database";
        found.compared_      = false;
      } else if (!theirs) {
        refuse(found, "old_unreadable",
               std::format("the database at {} cannot be read: {}", found.remembered_, words_of(theirs.error(), old)));
      } else {
        found.at_remembered_ = "engine_database";
        for (auto const& each : found.unfinished_) {
          if (auto const match = theirs->find(each.id_); match != theirs->end()) {
            found.shared_.push_back({.here_ = each, .there_ = match->second.state_});
          }
        }
        // That database may be the one this store serves.
        if (!beside(files)) {
          auto const  ours     = found.shared_.empty() ? std::nullopt : store_already_ours(files);
          auto const* variable = std::getenv("CENTURION_STORE");
          if (ours) {
            auto const unset = variable != nullptr && *variable != '\0' ? std::string_view{"Unset CENTURION_STORE: the"}
                                                                        : std::string_view{"The"};
            refuse(found, "store_not_beside",
                   std::format("there is still a database at {}, and the store {} is not the one beside this database, so it "
                               "may be that one's. {} store at {} already names this database. {}",
                               found.remembered_, found.store_, unset, ours->string(), shared_words(found)));
          } else {
            auto const shared =
                found.shared_.empty()
                    ? std::string{}
                    : std::format("{} unfinished here {} also in it. ",
                                  found.shared_.size() == 1 ? std::string{"1 run"} : std::format("{} runs", found.shared_.size()),
                                  found.shared_.size() == 1 ? "is" : "are");
            refuse(found, "store_not_beside",
                   std::format("there is still a database at {}, and the store {} is not the one beside this database, so it "
                               "may be that one's. {}{}",
                               found.remembered_, found.store_, shared, advice(files)));
          }
        }
      }
    }
  }
  if (found.at_remembered_ == "nothing" || found.at_remembered_ == "not_engine_database") {
    found.uncompared_ = found.unfinished_.size();
  }
  if (found.refusal_) {
    return;
  }
  auto missing = std::vector<std::string>{};
  for (auto const& id : named) {
    if (!mine.contains(id)) {
      missing.push_back(id);
    }
  }
  found.missing_ = missing.size();
  if (!named.empty() && missing.size() == named.size()) {
    auto words = std::format("the store {} is not of this database: none of the runs it names is in it:", found.store_);
    for (auto at = std::size_t{0}; at < std::min(missing.size(), named_in_full); ++at) {
      words += " " + missing[at];
    }
    refuse(found, "unrelated", std::move(words));
    return;
  }
  // With no run named, or only some of them here, as in two homes copied from one another, the places decide.
  if ((named.empty() || !missing.empty()) && !beside(files)) {
    refuse(found, "cannot_tell",
           std::format("the store {} {}, and it is not the one beside the database, so whether the two belong together cannot "
                       "be told",
                       found.store_, named.empty() ? "names no run" : "names runs that are not in this database"));
    return;
  }
  if (!found.shared_.empty()) {
    refuse(found, "shared_runs", shared_words(found));
  }
}

/// Refuses a rewrite that would be made but for who is at work: on this database first, then on the other, so that
/// neither hides anything else that is wrong.
auto refuse_held(report& found, bool served) -> void {
  if (found.would_ != "rewrite") {
    return;
  }
  if (served) {
    refuse(found, "busy", "a daemon or a run holds this database; stop it (`serve stop`) and wait for runs to end");
  } else if (found.old_held_) {
    refuse(found, "old_in_use",
           std::format("a daemon or a run holds {}; stop it with `centurion --database {} serve stop`, or wait for the run",
                       found.remembered_, shell_word(found.remembered_)));
  }
}

/// Reads both and says what may be done.
auto look(copies::selection const& files, bool served) -> std::expected<report, copies::failure> {
  auto found        = report{};
  found.database_   = store::identity_of(files.named_);
  found.store_      = files.store_.string();
  found.would_      = "nothing";
  auto const unread = [](fs::path const& path, std::string_view why) {
    return fail(copies::code::unreadable, std::format("cannot read {}: {}", path.string(), why));
  };
  // Before anything else: a file of something else is left as it is.
  auto const mine = runs_of(files.database_);
  if (arrived.load() != 0) {
    return unread(files.database_, "interrupted");
  }
  if (!mine && mine.error().code() == engine::store::error_code::not_engine_database) {
    return fail(copies::code::not_engine_database, std::format("{} is not a database of the engine", files.database_.string()));
  }
  if (!mine) {
    return unread(files.database_, words_of(mine.error(), files.database_));
  }
  for (auto const& [id, each] : *mine) {
    if (!ended(each.state_)) {
      found.unfinished_.push_back(each);
    }
  }
  if (!there_is(files.store_)) {
    found.state_      = "no_store";
    found.uncompared_ = found.unfinished_.size(); // there is no other path to compare with
    return found;
  }
  auto opened = source::of(files.store_, served);
  if (!opened) {
    return unread(files.store_, opened.error());
  }
  auto remembered = remembered_by(*opened);
  if (!remembered) {
    return unread(files.store_, remembered.error());
  }
  found.remembered_ = std::move(*remembered);
  if (found.remembered_.empty()) {
    found.state_      = "unnamed";
    found.uncompared_ = found.unfinished_.size();
    return found;
  }
  if (found.remembered_ == found.database_) {
    found.state_ = "belongs";
    return found;
  }
  found.state_     = "other_database";
  found.would_     = "rewrite";
  auto const named = named_runs(*opened);
  if (!named) {
    return unread(files.store_, named.error());
  }
  compare(found, files, *named, *mine);
  return found;
}

/// Whether the store's record of versions can no longer be trusted, and if so marks it in the open transaction: a command
/// that ran while the store named another database, as a `run cancel`, has written no version. A store without the record
/// has nothing to mark: it is judged by the schema alone.
auto mark_unknown(sqlite3* open, std::string const& database, std::string_view own) -> std::expected<bool, std::string> {
  auto* statement = static_cast<sqlite3_stmt*>(nullptr);
  if (sqlite3_prepare_v2(open, store::newest_version_query, -1, &statement, nullptr) != SQLITE_OK) {
    return false; // no record
  }
  auto       label = std::string{};
  auto const row   = sqlite3_step(statement) == SQLITE_ROW;
  if (row) {
    auto const* text = sqlite3_column_text(statement, 0);
    label            = text == nullptr ? "" : reinterpret_cast<char const*>(text);
  }
  sqlite3_finalize(statement);
  if (!row || copies::record_holds(database, label, own)) {
    return false;
  }
  // The marker goes last, where a command that records itself later puts its own after it.
  for (auto const* sql : {"update version_uses set id = (select max(id) from version_uses) + 1, used_at = current_timestamp "
                          "where version = 'unknown' and id < (select max(id) from version_uses)",
                          "insert into version_uses (version) select 'unknown' "
                          "where not exists (select 1 from version_uses where version = 'unknown')"}) {
    if (sqlite3_exec(open, sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
      return std::unexpected(std::string{sqlite3_errmsg(open)});
    }
  }
  return true;
}

/// Writes the path, in one transaction, over the one that was looked at and no other. Gives whether the store's record of
/// versions was marked as not to be trusted.
auto write(report const& found, std::string_view own) -> std::expected<bool, copies::failure> {
  auto*      raw    = static_cast<sqlite3*>(nullptr);
  auto       result = sqlite3_open_v2(found.store_.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
  auto       open   = std::unique_ptr<sqlite3, close_database>{raw};
  auto const wrong  = [&] {
    return fail(copies::code::failed,
                std::format("cannot write {}: {}", found.store_, raw != nullptr ? sqlite3_errmsg(raw) : sqlite3_errstr(result)));
  };
  if (result != SQLITE_OK) {
    return wrong();
  }
  sqlite3_busy_timeout(raw, busy_wait_ms);
  result = sqlite3_exec(raw, "begin immediate", nullptr, nullptr, nullptr);
  if (result != SQLITE_OK) {
    return wrong();
  }
  auto* statement = static_cast<sqlite3_stmt*>(nullptr);
  result = sqlite3_prepare_v2(raw, "update store_identity set engine_database = ?1 where id = 1 and engine_database = ?2", -1,
                              &statement, nullptr);
  if (result != SQLITE_OK) {
    return wrong();
  }
  sqlite3_bind_text(statement, 1, found.database_.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 2, found.remembered_.c_str(), -1, SQLITE_TRANSIENT);
  result = sqlite3_step(statement);
  sqlite3_finalize(statement);
  if (result != SQLITE_DONE || sqlite3_changes(raw) != 1) {
    return wrong();
  }
  auto const marked = mark_unknown(raw, found.database_, own);
  if (!marked) {
    return fail(copies::code::failed, std::format("cannot write {}: {}", found.store_, marked.error()));
  }
  result = sqlite3_exec(raw, "commit", nullptr, nullptr, nullptr);
  if (result != SQLITE_OK) {
    return wrong();
  }
  return *marked;
}

auto write_run(json::writer& out, run const& each) -> void {
  out.key("id").value(each.id_).key("root_run_id").value(each.root_).key("workflow").value(each.workflow_);
  out.key("version").value(each.version_);
}

} // namespace

auto rejoin(database_copy::selection const& files, bool only_check, std::string_view own_version,
            database_copy::caller_locks const& locks) -> std::expected<report, database_copy::failure> {
  struct ::stat at{};
  if (::stat(files.database_.c_str(), &at) != 0 || !S_ISREG(at.st_mode)) {
    return fail(copies::code::no_database, std::format("there is no database at {}", files.database_.string()));
  }
  if (auto const given = copies::check_locks(files, locks); !given) {
    return std::unexpected(given.error());
  }
  auto const read = [&](bool served) {
    auto const guard = deferred_signals{};
    return look(files, served);
  };
  auto const served = held(files.named_, locks);
  auto       found  = read(served);
  if (!found) {
    return found;
  }
  found->held_ = served;
  refuse_held(*found, served);
  if (only_check || found->would_ != "rewrite") {
    return found; // no lock file is made for a call that writes nothing
  }
  auto const quiet = copies::hold_quiet(files, locks);
  if (!quiet) {
    if (quiet.error().code_ != copies::code::busy) {
      return std::unexpected(quiet.error());
    }
    found->held_ = true;
    refuse(*found, "busy", quiet.error().message_);
    return found;
  }
  // Read again with nobody else at work.
  found = read(false);
  if (found) {
    refuse_held(*found, false);
  }
  if (!found || found->would_ != "rewrite") {
    return found;
  }
  auto const written = write(*found, own_version);
  if (!written) {
    return std::unexpected(written.error());
  }
  found->done_          = true;
  found->label_unknown_ = *written;
  return found;
}

auto to_json(report const& found) -> std::string {
  auto out = json::writer{};
  out.begin_object().key("format").value(report_format).key("done").value(found.done_);
  out.key("database").value(found.database_).key("store").value(found.store_).key("remembered");
  if (found.remembered_.empty()) {
    out.null();
  } else {
    out.value(found.remembered_);
  }
  out.key("state").value(found.state_).key("would").value(found.would_).key("held").value(found.held_).key("refusal");
  if (found.refusal_) {
    out.begin_object().key("code").value(found.refusal_->code_).key("message").value(found.refusal_->message_).end_object();
  } else {
    out.null();
  }
  out.key("unfinished").begin_array();
  for (auto const& each : found.unfinished_) {
    out.begin_object();
    write_run(out, each);
    out.key("state").value(each.state_).key("principal").value(owner_of(each)).end_object();
  }
  out.end_array().key("shared").begin_array();
  for (auto const& each : found.shared_) {
    out.begin_object();
    write_run(out, each.here_);
    out.key("principal").value(owner_of(each.here_)).key("here").value(each.here_.state_).key("there").value(each.there_);
    out.end_object();
  }
  out.end_array().key("compared").value(found.compared_).key("at_remembered");
  if (found.at_remembered_.empty()) {
    out.null();
  } else {
    out.value(found.at_remembered_);
  }
  out.key("missing").value(static_cast<std::uint64_t>(found.missing_));
  out.key("uncompared_runs").value(static_cast<std::uint64_t>(found.uncompared_));
  out.end_object();
  return out.finish().value_or("{}");
}

} // namespace centurion::host::database_rejoin
