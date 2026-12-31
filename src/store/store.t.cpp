// Centurion's store: its location, its migration series under `_centurion_migrations`, its identity, the plan record,
// the gate and steering records and the spec record.
// Every case works in a temporary directory; none touches an engine database.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

import std;
import centurion.engine.log;
import centurion.engine.store.sqlite;
import centurion.store;

namespace {

namespace fs     = std::filesystem;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;

/// The engine database the test stores belong to, as `store::identity_of` would name it.
constexpr auto identity = std::string_view{"/engine/centurion.db"};
/// How many migrations the store has (0001_plan to 0021_version_uses).
constexpr auto migration_count = 21;

/// A directory that exists for one test.
class directory {
  fs::path _root;

public:
  directory() {
    auto pattern = (fs::temp_directory_path() / "centurion-store-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  directory(directory const&)                    = delete;
  auto operator=(directory const&) -> directory& = delete;
  ~directory() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto path(std::string_view name = "centurion-store.db") const -> fs::path {
    return _root / name;
  }
};

/// The first integer a query returns.
auto scalar(store::database& db, std::string_view sql) -> std::int64_t {
  sqlite::statement statement;
  REQUIRE(statement.prepare(db.native_handle(), sql).has_value());
  REQUIRE(sqlite3_step(statement.get()) == SQLITE_ROW);
  return sqlite3_column_int64(statement.get(), 0);
}

/// Runs statements that return nothing.
void run(store::database& db, std::string_view sql) {
  REQUIRE(sqlite::execute_sql(db.native_handle(), sql, "test").has_value());
}

auto sample_plan() -> store::plan {
  return store::plan{.summary_ = "Add the feature in two steps.",
                     .steps_   = {
                         store::plan_step{.id_             = "first",
                                          .title_          = "Write the failing test",
                                          .commit_message_ = "test: the feature",
                                          .paths_          = {"src/a.cpp", "src/a.t.cpp"},
                                          .checks_         = {store::plan_check{.name_ = "unit", .argv_ = {"make", "test"}}},
                                          .instructions_   = "Add a test.\nIt must fail."},
                         store::plan_step{.id_             = "second",
                                          .title_          = "Make it pass",
                                          .commit_message_ = "feat: the feature",
                                          .paths_          = {},
                                          .checks_         = {},
                                          .instructions_   = "Implement it."},
                     }};
}

/// The embedded scripts as owned text, so a test can change or extend them.
auto owned_scripts() -> std::vector<std::pair<std::string, std::string>> {
  std::vector<std::pair<std::string, std::string>> scripts;
  for (auto const& file : store::migration_files()) {
    scripts.emplace_back(std::string{file.name_}, std::string{file.sql_});
  }
  return scripts;
}

auto migrator_for(std::vector<std::pair<std::string, std::string>> const& scripts) -> sqlite::migrator {
  std::vector<sqlite::migration_file> files;
  for (auto const& [name, sql] : scripts) {
    files.push_back({.name_ = name, .sql_ = sql});
  }
  auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
  REQUIRE(set.has_value());
  return std::move(*set);
}

auto raw_open(fs::path const& path) -> store::database {
  auto opened = store::database::open(sqlite::options{.path_ = path});
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto mode_of(fs::path const& path) -> unsigned {
  struct ::stat info{};
  REQUIRE(::stat(path.c_str(), &info) == 0);
  return static_cast<unsigned>(info.st_mode & 0777);
}

auto file_bytes(fs::path const& path) -> std::string {
  std::ifstream in{path, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

constexpr std::string_view spec_text = "# Spec\nline two\nline three\nline four\n";

auto blob_of(char digit) -> std::string {
  return std::string(40, digit);
}

auto sample_version(std::string_view text = spec_text, char digit = 'a') -> store::spec_version_record {
  return store::spec_version_record{.path_       = "docs/spec.md",
                                    .blob_       = blob_of(digit),
                                    .bytes_      = static_cast<std::int64_t>(text.size()),
                                    .line_count_ = store::count_lines(text),
                                    .text_       = std::string{text}};
}

/// A batch of three comments on the first version of the sample spec, for the gate `phase-0.gate-<tag>` that @p conductor
/// opened, with its identifier.
auto sample_batch(std::string_view tag = "1", char digit = 'a', std::string_view conductor = "conductor-1") -> store::spec_batch {
  store::spec_batch batch{.batch_id_    = {},
                          .gate_run_id_ = std::string{conductor},
                          .gate_key_    = std::format("phase-0.gate-{}", tag),
                          .spec_path_   = "docs/spec.md",
                          .blob_        = blob_of(digit),
                          .actor_kind_  = "person",
                          .by_claimed_  = "alice",
                          .comments_    = {}};
  batch.comments_.push_back(store::spec_comment{.id_             = "c1",
                                                .kind_           = "replace",
                                                .first_line_     = 2,
                                                .last_line_      = 3,
                                                .quote_          = "line two\nline three",
                                                .requirement_id_ = "R12",
                                                .text_           = "Say it better.",
                                                .replacement_    = "better two\nbetter three"});
  batch.comments_.push_back(store::spec_comment{.id_             = "c2",
                                                .kind_           = "delete",
                                                .first_line_     = 4,
                                                .last_line_      = 4,
                                                .quote_          = "line four",
                                                .requirement_id_ = std::nullopt,
                                                .text_           = "",
                                                .replacement_    = std::nullopt});
  batch.comments_.push_back(store::spec_comment{.id_             = "c3",
                                                .kind_           = "remark",
                                                .first_line_     = 1,
                                                .last_line_      = 1,
                                                .quote_          = "# Spec",
                                                .requirement_id_ = std::nullopt,
                                                .text_           = "Is this the title?",
                                                .replacement_    = std::nullopt});
  batch.batch_id_ = store::batch_id(batch);
  return batch;
}

/// Records the gate a batch answers, as a workflow's `wf.gate` does before anyone can answer it, then the batch itself.
auto put_batch(store::database& db, std::string_view run, std::string_view conductor, store::spec_batch const& batch)
    -> std::expected<store::put_batch_result, store::error> {
  auto gate =
      store::put_gate(db, run, batch.gate_run_id_, batch.gate_key_,
                      store::gate{.name_ = "spec", .summary_ = "Review the spec", .answers_ = {"approve", "reject", "revise"}});
  if (!gate) {
    return std::unexpected(std::move(gate.error()));
  }
  return store::put_spec_batch(db, run, conductor, batch);
}

/// The same batch with another member changed and its identifier recomputed.
auto with_id(store::spec_batch batch) -> store::spec_batch {
  batch.batch_id_ = store::batch_id(batch);
  return batch;
}

auto answers_for(store::spec_batch const& batch, std::string_view verdict = "applied") -> store::spec_answered {
  store::spec_answered answered{.batch_id_ = batch.batch_id_, .answers_ = {}};
  for (auto const& item : batch.comments_) {
    answered.answers_.push_back(store::spec_answer{
        .comment_id_ = item.id_, .verdict_ = std::string{verdict}, .text_ = std::format("Done for {}.", item.id_)});
  }
  return answered;
}

auto opened(directory const& dir) -> store::database {
  auto db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  return std::move(*db);
}

/// Each word of every line of @p text, to look for names a file must not hold.
auto words_of(std::string_view text) -> std::set<std::string> {
  std::set<std::string> words;
  std::string           word;
  for (auto const character : text) {
    auto const inner = std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_' || character == ':';
    if (inner) {
      word += static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    } else {
      if (!word.empty()) {
        words.insert(word);
      }
      word.clear();
    }
  }
  if (!word.empty()) {
    words.insert(word);
  }
  return words;
}

} // namespace

TEST_CASE("the store's location follows CENTURION_STORE, then the engine's file", "[store][location]") {
  auto const here = fs::current_path();
  SECTION("it sits beside the engine's file, named from its stem") {
    CHECK(store::location("/var/lib/centurion/centurion.db", "") == fs::path{"/var/lib/centurion/centurion-store.db"});
    CHECK(store::location("/data/run/other.sqlite", "") == fs::path{"/data/run/other-store.db"});
    CHECK(store::location("/data/noext", "") == fs::path{"/data/noext-store.db"});
  }
  SECTION("a relative engine path gives an absolute store path") {
    CHECK(store::location("centurion.db", "") == here / "centurion-store.db");
    CHECK(store::location("sub/../x/engine.db", "") == here / "x" / "engine-store.db");
  }
  SECTION("CENTURION_STORE wins, and is made absolute") {
    CHECK(store::location("/var/lib/centurion/centurion.db", "/srv/own.db") == fs::path{"/srv/own.db"});
    CHECK(store::location(":memory:", "/srv/own.db") == fs::path{"/srv/own.db"});
    CHECK(store::location("/var/lib/centurion/centurion.db", "own.db") == here / "own.db");
  }
  SECTION("an in-memory engine database with no CENTURION_STORE has no store") {
    CHECK_FALSE(store::location(":memory:", "").has_value());
    CHECK_FALSE(store::location("file::memory:?cache=shared", "").has_value());
    CHECK_FALSE(store::location("", "").has_value());
  }
}

TEST_CASE("a fresh store is migrated under its own version table", "[store][migrate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps')") == 2);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('spec_versions', 'spec_batches', 'spec_comments', "
                    "'spec_answers')") == 4);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('gates', 'gate_answers', 'gate_settlements')") == 3);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('steering_notes', 'store_identity')") == 2);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name = 'workspace_snapshots'") == 1);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('pull_requests', 'reviews', 'review_findings', "
                    "'decisions')") == 4);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name = 'delivery_requests'") == 1);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('actors', 'action_grants')") == 2);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name = 'model_calls'") == 1);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name like '%engine%' or name like '_sqlx%'") == 0);
  CHECK(scalar(*db, "select count(*) from pragma_database_list where name not in ('main', 'temp')") == 0);
  CHECK(scalar(*db, "pragma foreign_keys") == 1);
  CHECK(scalar(*db, "pragma busy_timeout") == 5000);
}

TEST_CASE("migrating twice changes nothing", "[store][migrate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::migrate(*db).has_value());
  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  auto again = store::open_writer(dir.path(), identity);
  REQUIRE(again.has_value());
  CHECK(scalar(*again, "select count(*) from _centurion_migrations") == migration_count);
}

TEST_CASE("openers racing on a fresh file all succeed and leave one version row", "[store][migrate][race]") {
  for (auto round = 0; round < 12; ++round) {
    directory const dir;
    constexpr auto  openers = 6;
    std::latch      start{openers};
    std::atomic_int failures{0};
    {
      std::vector<std::jthread> threads;
      for (auto index = 0; index < openers; ++index) {
        threads.emplace_back([&, index] {
          start.arrive_and_wait();
          // Writers migrate; a reader of a file that exists but is not yet migrated races them and changes nothing.
          auto opened = index % 2 == 0 ? store::open_writer(dir.path(), identity).transform([](auto&&) { return true; })
                                       : store::open_reader(dir.path(), identity).transform([](auto&&) { return true; });
          if (!opened) {
            failures.fetch_add(1);
          }
        });
      }
    }
    CHECK(failures.load() == 0);
    auto db = store::open_writer(dir.path(), identity);
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
    CHECK(scalar(*db, "select count(*) from plans") == 0);
  }
}

namespace {

/// Makes a migrator lose the race at every migration: when the migrating connection begins a transaction, another
/// connection applies the next migration first, so the script it is about to run finds its tables already made.
struct lost_races {
  fs::path                                         path_;
  std::vector<std::pair<std::string, std::string>> scripts_;
  int                                              applied_ = 0;
  int                                              failed_  = 0;

  void other_wins() {
    // The scripts come as pairs (up, down) in version order; the other connection applies one more pair each time.
    auto const wanted = static_cast<std::size_t>(applied_ + 1) * 2;
    if (wanted > scripts_.size()) {
      return;
    }
    auto const prefix = std::vector<std::pair<std::string, std::string>>(scripts_.begin(),
                                                                         scripts_.begin() + static_cast<std::ptrdiff_t>(wanted));
    auto       other  = raw_open(path_);
    if (migrator_for(prefix).run(other).has_value()) {
      ++applied_;
    } else {
      ++failed_;
    }
  }
};

int lose_at_begin(void* user, int action, char const* first, char const*, char const*, char const*) {
  if (action == SQLITE_TRANSACTION && first != nullptr && std::string_view{first} == "BEGIN") {
    static_cast<lost_races*>(user)->other_wins();
  }
  return SQLITE_OK;
}

} // namespace

TEST_CASE("a migrator that loses the race at every migration still finishes", "[store][migrate][race]") {
  directory const dir;
  auto            races = lost_races{.path_ = dir.path(), .scripts_ = owned_scripts()};
  std::ranges::sort(races.scripts_);
  REQUIRE(races.scripts_.size() == migration_count * 2);
  auto db = raw_open(dir.path());
  REQUIRE(sqlite3_set_authorizer(db.native_handle(), lose_at_begin, &races) == SQLITE_OK);
  auto migrated = store::migrate(db);
  sqlite3_set_authorizer(db.native_handle(), nullptr, nullptr);
  INFO(std::string{migrated.has_value() ? std::string_view{} : std::string_view{migrated.error().message()}});
  CHECK(migrated.has_value());
  CHECK(races.failed_ == 0);
  CHECK(races.applied_ == migration_count);
  CHECK(scalar(db, "select count(*) from _centurion_migrations") == migration_count);
}

TEST_CASE("a migration that fails for a reason that is not a race fails at once", "[store][migrate][race]") {
  directory const dir;
  auto            db = raw_open(dir.path());
  // A connection that may not write fails every migration the same way, whatever the other openers do.
  run(db, "pragma query_only = 1");
  auto const began    = std::chrono::steady_clock::now();
  auto       migrated = store::migrate(db);
  auto const took     = std::chrono::steady_clock::now() - began;
  REQUIRE_FALSE(migrated.has_value());
  CHECK(migrated.error().code() == store::error_code::migration_failed);
  // No attempt applied a version and the error is neither busy nor locked: retrying cannot help, so it does not wait.
  CHECK(took < std::chrono::seconds{5});
}

TEST_CASE("reverting every migration and applying them again restores the tables", "[store][migrate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const scripts = owned_scripts();
  auto const set     = migrator_for(scripts);

  for (auto version = migration_count; version >= 1; --version) {
    auto reverted = set.revert(*db);
    REQUIRE(reverted.has_value());
    CHECK(reverted->value_or(0) == version);
  }
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps', 'gates', 'gate_answers')") == 0);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('gate_settlements', 'steering_notes', 'store_identity', "
                    "'workspace_snapshots', 'pull_requests', 'reviews', 'review_findings', 'decisions', 'delivery_requests', "
                    "'actors', 'action_grants', 'model_calls')") == 0);
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == 0);

  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps')") == 2);
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());
}

namespace {

/// One `centurion.store` log record: its level, message and fields as text.
struct logged {
  centurion::engine::log::level                   level_;
  std::string                                     message_;
  std::map<std::string, std::string, std::less<>> fields_;
};

/// Records what `centurion.store` logs while it lives, and restores the stderr sink after.
class store_logs {
  std::shared_ptr<std::vector<logged>> _seen = std::make_shared<std::vector<logged>>();

public:
  store_logs() {
    centurion::engine::log::set_sink([seen = _seen](centurion::engine::log::record const& entry) {
      if (entry.component_ != "centurion.store") {
        return;
      }
      auto made = logged{.level_ = entry.level_, .message_ = std::string{entry.message_}, .fields_ = {}};
      for (auto const& field : entry.fields_) {
        made.fields_[std::string{field.key_}] = std::visit(
            [](auto const& value) -> std::string {
              if constexpr (std::is_same_v<std::decay_t<decltype(value)>, std::string_view>) {
                return std::string{value};
              } else {
                return std::format("{}", value);
              }
            },
            field.value_);
      }
      seen->push_back(std::move(made));
    });
  }
  store_logs(store_logs const&)                    = delete;
  auto operator=(store_logs const&) -> store_logs& = delete;
  ~store_logs() {
    centurion::engine::log::set_sink({});
  }
  [[nodiscard]] auto seen() const -> std::vector<logged> const& {
    return *_seen;
  }
};

} // namespace

TEST_CASE("the store logs its open, its migration from and to a version, and a failed open, naming no path",
          "[store][migrate][log]") {
  directory const dir;
  auto const      logs = store_logs{};
  {
    auto db = store::open_writer(dir.path(), identity);
    REQUIRE(db.has_value());
  }
  auto const& first = logs.seen();
  REQUIRE(first.size() == 2);
  CHECK(first[0].message_ == "store migrated");
  CHECK(first[0].fields_.at("from_version") == "0");
  CHECK(first[0].fields_.at("to_version") == std::format("{}", migration_count));
  CHECK(first[1].message_ == "store opened");
  CHECK(first[1].level_ == centurion::engine::log::level::info);

  // Opened again, nothing is migrated.
  REQUIRE(store::open_writer(dir.path(), identity).has_value());
  REQUIRE(logs.seen().size() == 3);
  CHECK(logs.seen()[2].message_ == "store opened");

  // Another engine database's caller is refused, with its code and no path.
  REQUIRE_FALSE(store::open_writer(dir.path(), "/elsewhere/other.db").has_value());
  REQUIRE(logs.seen().size() == 4);
  auto const& failed = logs.seen()[3];
  CHECK(failed.message_ == "store failed to open");
  CHECK(failed.level_ == centurion::engine::log::level::error);
  CHECK(failed.fields_.at("code") == "store_mismatch");
  for (auto const& each : logs.seen()) {
    for (auto const& [key, value] : each.fields_) {
      CHECK_FALSE(value.contains(dir.path().parent_path().string()));
    }
  }
}

TEST_CASE("a store whose applied migration changed is refused as written by a newer centurion", "[store][migrate]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    for (auto& [name, sql] : scripts) {
      if (name.ends_with(".up.sql")) {
        sql += "\n-- edited after it was applied\n";
      }
    }
    auto db = raw_open(dir.path());
    REQUIRE(migrator_for(scripts).run(db).has_value());
  }
  SECTION("a writer refuses it") {
    auto db = store::open_writer(dir.path(), identity);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::version_skew);
    CHECK(db.error().message().contains("newer centurion"));
  }
  SECTION("a reader refuses it") {
    auto db = store::open_reader(dir.path(), identity);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::version_skew);
  }
}

TEST_CASE("a store with a version this binary does not know is refused and left as it is", "[store][migrate]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    scripts.emplace_back("0022_later.up.sql", "create table later (a integer);");
    scripts.emplace_back("0022_later.down.sql", "drop table later;");
    auto db = raw_open(dir.path());
    REQUIRE(migrator_for(scripts).run(db).has_value());
  }
  auto opened = store::open_writer(dir.path(), identity);
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error().code() == store::error_code::version_skew);

  auto db = raw_open(dir.path());
  CHECK(scalar(db, "select count(*) from _centurion_migrations") == migration_count + 1);
  CHECK(scalar(db, "select count(*) from sqlite_master where name = 'later'") == 1);
}

TEST_CASE("a plan revision is recorded and read back", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const plan = sample_plan();

  auto put = store::put_plan(*db, "root-run", "writer-run", 1, plan);
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->sha256_ == store::digest(plan));
  CHECK(put->sha256_.size() == 64);

  auto read = store::get_plan(*db, "root-run", 1);
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  auto const& stored = **read;
  CHECK(stored.run_id_ == "root-run");
  CHECK(stored.revision_ == 1);
  CHECK(stored.writer_run_id_ == "writer-run");
  CHECK(stored.sha256_ == put->sha256_);
  CHECK(stored.recorded_at_ms_ > 0);
  CHECK(stored.content_.summary_ == plan.summary_);
  REQUIRE(stored.content_.steps_.size() == 2);
  CHECK(stored.content_.steps_[0].id_ == "first");
  CHECK(stored.content_.steps_[0].instructions_ == "Add a test.\nIt must fail.");
  CHECK(stored.content_.steps_[0].paths_ == std::vector<std::string>{"src/a.cpp", "src/a.t.cpp"});
  REQUIRE(stored.content_.steps_[0].checks_.size() == 1);
  CHECK(stored.content_.steps_[0].checks_[0].name_ == "unit");
  CHECK(stored.content_.steps_[0].checks_[0].argv_ == std::vector<std::string>{"make", "test"});
  CHECK(stored.content_.steps_[1].id_ == "second");
  CHECK(stored.content_.steps_[1].paths_.empty());
  CHECK(stored.content_.steps_[1].checks_.empty());
  CHECK(store::digest(stored.content_) == stored.sha256_);
}

TEST_CASE("the latest revision is read unless one is named", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto second     = sample_plan();
  second.summary_ = "A different plan.";
  second.steps_.pop_back();
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());
  REQUIRE(store::put_plan(*db, "run", "run", 2, second).has_value());
  REQUIRE(store::put_plan(*db, "other", "other", 1, sample_plan()).has_value());

  auto latest = store::get_plan(*db, "run", std::nullopt);
  REQUIRE(latest.has_value());
  REQUIRE(latest->has_value());
  CHECK((*latest)->revision_ == 2);
  CHECK((*latest)->content_.steps_.size() == 1);

  auto first = store::get_plan(*db, "run", 1);
  REQUIRE(first.has_value());
  REQUIRE(first->has_value());
  CHECK((*first)->content_.steps_.size() == 2);

  auto missing_revision = store::get_plan(*db, "run", 3);
  REQUIRE(missing_revision.has_value());
  CHECK_FALSE(missing_revision->has_value());
  auto missing_run = store::get_plan(*db, "nobody", std::nullopt);
  REQUIRE(missing_run.has_value());
  CHECK_FALSE(missing_run->has_value());
}

TEST_CASE("an identical repeat changes nothing", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto first = store::put_plan(*db, "run", "writer-1", 1, sample_plan());
  REQUIRE(first.has_value());
  auto const recorded = scalar(*db, "select recorded_at_ms from plans");
  std::this_thread::sleep_for(std::chrono::milliseconds{15});

  auto again = store::put_plan(*db, "run", "writer-2", 1, sample_plan());
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  CHECK(again->sha256_ == first->sha256_);
  CHECK(scalar(*db, "select count(*) from plans") == 1);
  CHECK(scalar(*db, "select count(*) from plan_steps") == 2);
  CHECK(scalar(*db, "select recorded_at_ms from plans") == recorded);
  CHECK(scalar(*db, "select count(*) from plans where writer_run_id = 'writer-1'") == 1);

  // A second connection to the same file sees the same single row set.
  auto other = store::open_writer(dir.path(), identity);
  REQUIRE(other.has_value());
  REQUIRE(store::put_plan(*other, "run", "writer-3", 1, sample_plan()).has_value());
  CHECK(scalar(*other, "select count(*) from plan_steps") == 2);
}

TEST_CASE("different content under the same key is a conflict and changes nothing", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());

  auto changed             = sample_plan();
  changed.steps_[1].title_ = "Make it pass, differently";
  auto refused             = store::put_plan(*db, "run", "run", 1, changed);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == store::error_code::record_conflict);
  CHECK(scalar(*db, "select count(*) from plan_steps where title = 'Make it pass'") == 1);
  CHECK(scalar(*db, "select count(*) from plan_steps where title like '%differently'") == 0);
  CHECK(scalar(*db, "select count(*) from plans") == 1);
}

TEST_CASE("a refused plan writes nothing", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refuse = [&](store::plan const& candidate, std::string_view why) {
    INFO(why);
    auto result = store::put_plan(*db, "run", "run", 1, candidate);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == store::error_code::invalid_input);
    CHECK(scalar(*db, "select count(*) from plans") == 0);
    CHECK(scalar(*db, "select count(*) from plan_steps") == 0);
  };

  auto plan = sample_plan();
  plan.summary_.clear();
  refuse(plan, "empty summary");
  plan = sample_plan();
  plan.steps_.clear();
  refuse(plan, "no steps");
  plan = sample_plan();
  plan.steps_.assign(13, sample_plan().steps_[0]);
  refuse(plan, "more than 12 steps");
  plan               = sample_plan();
  plan.steps_[1].id_ = "first";
  refuse(plan, "repeated step id");
  plan               = sample_plan();
  plan.steps_[0].id_ = "Upper";
  refuse(plan, "an id outside a-z0-9_-");
  plan                  = sample_plan();
  plan.steps_[0].title_ = "two\nlines";
  refuse(plan, "a newline in a one-line field");
  plan                         = sample_plan();
  plan.steps_[0].instructions_ = std::string("bad\0byte", 8);
  refuse(plan, "a NUL byte");
  plan                         = sample_plan();
  plan.steps_[0].instructions_ = "\xff\xfe";
  refuse(plan, "text that is not UTF-8");
  plan                         = sample_plan();
  plan.steps_[0].instructions_ = "   \n ";
  refuse(plan, "blank instructions");
  plan = sample_plan();
  plan.steps_[0].paths_.assign(17, "a");
  refuse(plan, "17 paths");
  plan = sample_plan();
  plan.steps_[0].checks_.assign(5, store::plan_check{.name_ = "c", .argv_ = {"make"}});
  refuse(plan, "5 checks");
  plan = sample_plan();
  plan.steps_[0].checks_[0].argv_.clear();
  refuse(plan, "a check without argv");
  plan = sample_plan();
  for (auto& step : plan.steps_) {
    step.instructions_.assign(4000, 'x');
    step.paths_.assign(16, std::string(256, 'p'));
  }
  plan.steps_.resize(2);
  plan.steps_.insert(plan.steps_.end(), 6, plan.steps_[0]);
  for (auto index = 0uz; index < plan.steps_.size(); ++index) {
    plan.steps_[index].id_ = std::format("step-{}", index);
  }
  refuse(plan, "a plan over 48 KiB");
}

TEST_CASE("run identifiers and revisions are bounded", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(store::put_plan(*db, "", "w", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, "r", "", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, std::string(129, 'r'), "w", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, "r", "w", 0, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, std::string(128, 'r'), "w", 1, sample_plan()).has_value());
}

TEST_CASE("deleting a plan removes its steps", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());
  run(*db, "delete from plans");
  CHECK(scalar(*db, "select count(*) from plan_steps") == 0);
  CHECK(sqlite::execute_sql(db->native_handle(), "insert into plan_steps values ('x', 1, 1, 'a', 't', 'c', '[]', '[]', 'i')",
                            "orphan")
            .has_value() == false);
}

TEST_CASE("a reader of a missing file finds nothing and creates nothing", "[store][open]") {
  directory const dir;
  auto            db = store::open_reader(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK_FALSE(db->has_value());
  CHECK_FALSE(fs::exists(dir.path()));
}

TEST_CASE("a reader of an existing file that is not yet migrated reads nothing and migrates nothing", "[store][open]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
    run(db, "create table unrelated (a integer)");
  }
  auto db = store::open_reader(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(db->has_value());
  auto& connection = (*db)->connection_;
  CHECK(scalar(connection, "select count(*) from sqlite_master where name in ('_centurion_migrations', 'plans')") == 0);
  auto plan = store::get_plan(connection, "run", std::nullopt);
  REQUIRE(plan.has_value());
  CHECK_FALSE(plan->has_value());
  auto gates = store::list_gates(connection, "run");
  REQUIRE(gates.has_value());
  CHECK(gates->empty());
  CHECK(scalar(connection, "select count(*) from sqlite_master where name in ('_centurion_migrations', 'plans', 'gates')") == 0);
}

TEST_CASE("a reader reads a recorded plan while another connection holds a write transaction", "[store][open]") {
  directory const dir;
  auto            writer = store::open_writer(dir.path(), identity);
  REQUIRE(writer.has_value());
  REQUIRE(store::put_plan(*writer, "run", "run", 1, sample_plan()).has_value());
  run(*writer, "begin immediate");

  auto reader = store::open_reader(dir.path(), identity);
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto plan = store::get_plan((*reader)->connection_, "run", std::nullopt);
  REQUIRE(plan.has_value());
  CHECK(plan->has_value());
  run(*writer, "rollback");
}

TEST_CASE("the store, its write-ahead log and shared memory are private to the owner", "[store][open]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());
  auto const wal = fs::path{dir.path().string() + "-wal"};
  auto const shm = fs::path{dir.path().string() + "-shm"};
  REQUIRE(fs::exists(wal));
  REQUIRE(fs::exists(shm));
  CHECK(mode_of(dir.path()) == 0600U);
  CHECK(mode_of(wal) == 0600U);
  CHECK(mode_of(shm) == 0600U);
}

TEST_CASE("opening a store does not widen the mode of a file that exists", "[store][open]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
    run(db, "create table unrelated (a integer)");
  }
  REQUIRE(::chmod(dir.path().c_str(), 0640) == 0);
  auto db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(mode_of(dir.path()) == 0640U);
}

TEST_CASE("a writer that cannot create the file says the store is unavailable", "[store][open]") {
  directory const dir;
  auto            db = store::open_writer(dir.path("missing-directory/store.db"), identity);
  REQUIRE_FALSE(db.has_value());
  CHECK(db.error().code() == store::error_code::store_unavailable);
}

TEST_CASE("the canonical form is stable and ordered", "[store][plan]") {
  auto const text = store::canonical(sample_plan());
  CHECK(
      text.starts_with(R"({"summary":"Add the feature in two steps.","steps":[{"id":"first","title":"Write the failing test",)"));
  CHECK(text.contains(R"("checks":[{"name":"unit","argv":["make","test"]}]})"));
  CHECK(store::digest(sample_plan()) == store::digest(sample_plan()));
  auto changed = sample_plan();
  std::ranges::swap(changed.steps_[0], changed.steps_[1]);
  CHECK(store::digest(changed) != store::digest(sample_plan()));
}

namespace {

/// The scripts before @p version, as a store written by an older centurion has them.
auto apply_older(fs::path const& path, std::int64_t versions) -> void {
  auto scripts = owned_scripts();
  std::erase_if(scripts, [&](auto const& entry) { return std::stoll(entry.first.substr(0, 4)) > versions; });
  auto db = raw_open(path);
  REQUIRE(migrator_for(scripts).run(db).has_value());
}

auto sample_gate() -> store::gate {
  return store::gate{.name_ = "review", .summary_ = "Review the change.\nThen decide.", .answers_ = {"approve", "reject"}};
}

constexpr auto gate_key = std::string_view{"phase-1.gate-1"};

auto sample_answer(std::string_view answer_id = "answer-1", std::string_view decision = "reject") -> store::gate_answer {
  return store::gate_answer{.answer_id_      = std::string{answer_id},
                            .interaction_id_ = "interaction-1",
                            .decision_       = std::string{decision},
                            .reason_         = "the second step is wrong",
                            .by_principal_   = "local"};
}

auto sample_note(std::string_view note_id = "note-1") -> store::steering_note {
  return store::steering_note{.note_id_       = std::string{note_id},
                              .target_run_id_ = "child-run",
                              .by_principal_  = "local",
                              .request_key_   = "key-1",
                              .note_          = "Prefer the smaller change."};
}

} // namespace

TEST_CASE("a store names the engine database it belongs to, and a writer for another one is refused", "[store][identity]") {
  directory const dir;
  {
    auto db = store::open_writer(dir.path(), "/engine/one.db");
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from store_identity") == 1);
  }
  SECTION("the same engine database opens again, and the row stays one") {
    auto db = store::open_writer(dir.path(), "/engine/one.db");
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from store_identity") == 1);
  }
  SECTION("a writer for another engine database is store_mismatch and the store is not changed") {
    auto db = store::open_writer(dir.path(), "/engine/two.db");
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::store_mismatch);
    CHECK(db.error().message().contains("/engine/one.db"));
    auto check = raw_open(dir.path());
    CHECK(scalar(check, "select count(*) from store_identity where engine_database = '/engine/one.db'") == 1);
    CHECK(scalar(check, "select count(*) from store_identity") == 1);
  }
  SECTION("a writer that may not migrate is refused the same way") {
    auto db = store::open_writer(dir.path(), "/engine/two.db", store::migration_mode::require);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::store_mismatch);
  }
  SECTION("a reader for another engine database reads and warns") {
    auto other = store::open_reader(dir.path(), "/engine/two.db");
    REQUIRE(other.has_value());
    REQUIRE(other->has_value());
    CHECK((*other)->warning_.contains("/engine/one.db"));
    auto same = store::open_reader(dir.path(), "/engine/one.db");
    REQUIRE(same.has_value());
    REQUIRE(same->has_value());
    CHECK((*same)->warning_.empty());
  }
}

TEST_CASE("the identity of an engine database is its resolved absolute path", "[store][identity]") {
  directory const dir;
  auto const      real = dir.path("real");
  fs::create_directory(real);
  fs::create_directory_symlink(real, dir.path("link"));
  CHECK(store::identity_of(dir.path("link/centurion.db")) == (real / "centurion.db").string());
  CHECK(store::identity_of(dir.path("real/../real/centurion.db")) == (real / "centurion.db").string());
  CHECK(store::identity_of(":memory:") == ":memory:");
  CHECK(store::identity_of("").empty() == false);
  CHECK(fs::path{store::identity_of("relative.db")}.is_absolute());
}

TEST_CASE("a reader leaves an older store as it is and reads what it has", "[store][open][migrate]") {
  directory const dir;
  apply_older(dir.path(), 1);
  {
    auto db = raw_open(dir.path());
    run(db, "insert into plans (run_id, revision, writer_run_id, summary, step_count, plan_sha256, recorded_at_ms) "
            "values ('run', 1, 'w', 's', 1, '0123456789012345678901234567890123456789012345678901234567890123', 1)");
  }
  {
    auto opened = store::open_reader(dir.path(), identity);
    REQUIRE(opened.has_value());
    REQUIRE(opened->has_value());
    auto& connection = (*opened)->connection_;
    CHECK(scalar(connection, "select count(*) from _centurion_migrations") == 1);
    CHECK(scalar(connection, "select count(*) from sqlite_master where name in ('store_identity', 'gates', 'steering_notes')") ==
          0);
    CHECK((*opened)->warning_.empty());
    // A table the store lacks has nothing recorded; a table it has is read.
    auto gates = store::list_gates(connection, "run");
    REQUIRE(gates.has_value());
    CHECK(gates->empty());
    auto note = store::get_steering_note(connection, "run", "note-1");
    REQUIRE(note.has_value());
    CHECK_FALSE(note->has_value());
    auto plan = store::get_plan(connection, "run", std::nullopt);
    REQUIRE(plan.has_value());
    CHECK(plan->has_value());
    auto version = store::get_spec_version(connection, "run", std::nullopt, std::nullopt);
    REQUIRE(version.has_value());
    CHECK_FALSE(version->has_value());
    auto batch = store::get_spec_batch(connection, "run", "conductor", std::string(64, 'a'));
    REQUIRE(batch.has_value());
    CHECK_FALSE(batch->has_value());
    auto history = store::spec_history(connection, "run");
    REQUIRE(history.has_value());
    CHECK(history->conductors_.empty());
  }
  auto check = raw_open(dir.path());
  CHECK(scalar(check, "select count(*) from _centurion_migrations") == 1);
  CHECK(scalar(check, "select count(*) from sqlite_master where name in ('store_identity', 'gates', 'steering_notes')") == 0);
}

TEST_CASE("a writer that may not migrate refuses an older store and an absent one, and never changes either",
          "[store][open][migrate]") {
  directory const dir;
  SECTION("an absent store is not created") {
    auto db = store::open_writer(dir.path(), identity, store::migration_mode::require);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::migration_required);
    CHECK(db.error().message().contains("restart centurion serve"));
    CHECK_FALSE(fs::exists(dir.path()));
  }
  SECTION("an older store is not migrated") {
    apply_older(dir.path(), 2);
    auto db = store::open_writer(dir.path(), identity, store::migration_mode::require);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::migration_required);
    auto check = raw_open(dir.path());
    CHECK(scalar(check, "select count(*) from _centurion_migrations") == 2);
    CHECK(scalar(check, "select count(*) from sqlite_master where name = 'gates'") == 0);
  }
  SECTION("a store that is current opens, and records the identity when it has none") {
    {
      auto db = raw_open(dir.path());
      REQUIRE(store::migrate(db).has_value());
    }
    auto db = store::open_writer(dir.path(), identity, store::migration_mode::require);
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from store_identity") == 1);
    REQUIRE(store::put_gate(*db, "run", "run", gate_key, sample_gate()).has_value());
  }
  SECTION("a store a newer centurion wrote is version_skew") {
    {
      auto scripts = owned_scripts();
      scripts.emplace_back("0022_later.up.sql", "create table later (a integer);");
      scripts.emplace_back("0022_later.down.sql", "drop table later;");
      auto db = raw_open(dir.path());
      REQUIRE(migrator_for(scripts).run(db).has_value());
    }
    auto db = store::open_writer(dir.path(), identity, store::migration_mode::require);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::version_skew);
  }
}

TEST_CASE("a gate is recorded once and read back", "[store][gate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto first = store::put_gate(*db, "root", "writer", gate_key, sample_gate());
  REQUIRE(first.has_value());
  CHECK(first->created_);
  CHECK(first->sha256_ == store::digest(sample_gate()));

  auto found = store::get_gate(*db, "root", "writer", gate_key);
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  CHECK((*found)->content_.name_ == "review");
  CHECK((*found)->content_.summary_ == "Review the change.\nThen decide.");
  CHECK((*found)->content_.answers_ == std::vector<std::string>{"approve", "reject"});
  CHECK((*found)->sha256_ == first->sha256_);
  CHECK((*found)->opened_at_ms_ > 0);

  SECTION("the same gate again changes nothing") {
    auto const before = scalar(*db, "select opened_at_ms from gates");
    auto       again  = store::put_gate(*db, "root", "writer", gate_key, sample_gate());
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(scalar(*db, "select count(*) from gates") == 1);
    CHECK(scalar(*db, "select opened_at_ms from gates") == before);
  }
  SECTION("other content under the same key is a conflict and changes nothing") {
    auto changed     = sample_gate();
    changed.summary_ = "Another summary.";
    auto again       = store::put_gate(*db, "root", "writer", gate_key, changed);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from gates where summary = 'Review the change.\nThen decide.'") == 1);
  }
  SECTION("the same key from another writer run is another gate") {
    REQUIRE(store::put_gate(*db, "root", "other-writer", gate_key, sample_gate()).has_value());
    auto all = store::list_gates(*db, "root");
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
    auto elsewhere = store::list_gates(*db, "another-root");
    REQUIRE(elsewhere.has_value());
    CHECK(elsewhere->empty());
  }
}

TEST_CASE("a gate that breaks the bounds is refused and writes nothing", "[store][gate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto refused = [&](store::gate const& value, std::string_view key = gate_key) {
    auto put = store::put_gate(*db, "root", "writer", key, value);
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code() == store::error_code::invalid_input);
  };
  auto with = [](auto change) {
    auto value = sample_gate();
    change(value);
    return value;
  };
  refused(with([](store::gate& g) { g.name_ = ""; }));
  refused(with([](store::gate& g) { g.name_ = "Has Capitals"; }));
  refused(with([](store::gate& g) { g.name_ = std::string(65, 'a'); }));
  refused(with([](store::gate& g) { g.summary_ = ""; }));
  refused(with([](store::gate& g) { g.summary_ = std::string(store::max_gate_summary_bytes + 1, 'a'); }));
  refused(with([](store::gate& g) { g.summary_ = "bad\x01text"; }));
  refused(with([](store::gate& g) { g.answers_ = {}; }));
  refused(with([](store::gate& g) { g.answers_ = {"approve", "approve"}; }));
  refused(with([](store::gate& g) { g.answers_ = {"Approve"}; }));
  refused(with([](store::gate& g) { g.answers_ = std::vector<std::string>(9, "a"); }));
  refused(sample_gate(), "gate-1");
  refused(sample_gate(), "phase-1.gate-");
  refused(sample_gate(), "phase-1234567.gate-1");
  CHECK(scalar(*db, "select count(*) from gates") == 0);
  // A summary of exactly the limit is allowed.
  auto edge     = sample_gate();
  edge.summary_ = std::string(store::max_gate_summary_bytes, 'a');
  CHECK(store::put_gate(*db, "root", "writer", gate_key, edge).has_value());
}

TEST_CASE("answers to a gate are attempts, and the gate stays open to more", "[store][gate][answer]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_gate(*db, "root", "writer", gate_key, sample_gate()).has_value());

  auto first = store::put_gate_answer(*db, "root", "writer", gate_key, sample_answer("answer-1"));
  REQUIRE(first.has_value());
  CHECK(first->created_);

  SECTION("the same attempt again is a no-op") {
    auto again = store::put_gate_answer(*db, "root", "writer", gate_key, sample_answer("answer-1"));
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(scalar(*db, "select count(*) from gate_answers") == 1);
  }
  SECTION("other content under the same attempt is a conflict") {
    auto changed    = sample_answer("answer-1");
    changed.reason_ = "another reason";
    auto again      = store::put_gate_answer(*db, "root", "writer", gate_key, changed);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == store::error_code::record_conflict);
  }
  SECTION("another attempt is recorded beside the first") {
    auto second = sample_answer("answer-2", "approve");
    second.reason_.clear();
    REQUIRE(store::put_gate_answer(*db, "root", "writer", gate_key, second).has_value());
    auto all = store::list_gate_answers(*db, "root", "writer", gate_key);
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 2);
    auto one = store::get_gate_answer(*db, "root", "writer", gate_key, "answer-2");
    REQUIRE(one.has_value());
    REQUIRE(one->has_value());
    CHECK((*one)->content_.decision_ == "approve");
    CHECK((*one)->content_.reason_.empty());
    CHECK((*one)->content_.by_principal_ == "local");
    CHECK((*one)->content_.interaction_id_ == "interaction-1");
  }
  SECTION("an answer is read back with its reason") {
    auto one = store::get_gate_answer(*db, "root", "writer", gate_key, "answer-1");
    REQUIRE(one.has_value());
    REQUIRE(one->has_value());
    CHECK((*one)->content_.reason_ == "the second step is wrong");
    auto missing = store::get_gate_answer(*db, "root", "writer", gate_key, "answer-9");
    REQUIRE(missing.has_value());
    CHECK_FALSE(missing->has_value());
    auto elsewhere = store::get_gate_answer(*db, "root", "other", gate_key, "answer-1");
    REQUIRE(elsewhere.has_value());
    CHECK_FALSE(elsewhere->has_value());
  }
  SECTION("a decision the gate does not accept, or a gate that is not recorded, is refused") {
    auto unknown = store::put_gate_answer(*db, "root", "writer", gate_key, sample_answer("answer-3", "maybe"));
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code() == store::error_code::invalid_input);
    auto none = store::put_gate_answer(*db, "root", "writer", "phase-2.gate-1", sample_answer("answer-3"));
    REQUIRE_FALSE(none.has_value());
    CHECK(none.error().code() == store::error_code::invalid_input);
    CHECK(none.error().message().contains("not recorded"));
    CHECK(scalar(*db, "select count(*) from gate_answers") == 1);
  }
  SECTION("the bounds of an answer are kept") {
    auto too_long    = sample_answer("answer-4");
    too_long.reason_ = std::string(store::max_reason_bytes + 1, 'a');
    CHECK_FALSE(store::put_gate_answer(*db, "root", "writer", gate_key, too_long).has_value());
    auto empty_by          = sample_answer("answer-4");
    empty_by.by_principal_ = "";
    CHECK_FALSE(store::put_gate_answer(*db, "root", "writer", gate_key, empty_by).has_value());
    auto no_interaction            = sample_answer("answer-4");
    no_interaction.interaction_id_ = "";
    CHECK_FALSE(store::put_gate_answer(*db, "root", "writer", gate_key, no_interaction).has_value());
    CHECK(scalar(*db, "select count(*) from gate_answers") == 1);
  }
  SECTION("deleting a gate deletes its answers and its settlement") {
    REQUIRE(store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = "answer-1", .decision_ = "reject"})
                .has_value());
    run(*db, "delete from gates");
    CHECK(scalar(*db, "select count(*) from gate_answers") == 0);
    CHECK(scalar(*db, "select count(*) from gate_settlements") == 0);
  }
}

TEST_CASE("the outcome of a gate is recorded once", "[store][gate][settlement]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_gate(*db, "root", "writer", gate_key, sample_gate()).has_value());

  SECTION("an outcome with an answer, and one without, are read back") {
    REQUIRE(store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = "answer-1", .decision_ = "approve"})
                .has_value());
    auto with = store::get_gate_settlement(*db, "root", "writer", gate_key);
    REQUIRE(with.has_value());
    REQUIRE(with->has_value());
    CHECK((*with)->content_.answer_id_ == std::optional<std::string>{"answer-1"});
    CHECK((*with)->content_.decision_ == "approve");
    CHECK((*with)->settled_at_ms_ > 0);

    REQUIRE(store::put_gate(*db, "root", "writer", "phase-1.gate-2", sample_gate()).has_value());
    REQUIRE(
        store::put_gate_settlement(*db, "root", "writer", "phase-1.gate-2", {.answer_id_ = std::nullopt, .decision_ = "reject"})
            .has_value());
    auto without = store::get_gate_settlement(*db, "root", "writer", "phase-1.gate-2");
    REQUIRE(without.has_value());
    REQUIRE(without->has_value());
    CHECK_FALSE((*without)->content_.answer_id_.has_value());
    auto all = store::list_gate_settlements(*db, "root");
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
  }
  SECTION("the same outcome again is a no-op, another is a conflict") {
    REQUIRE(store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = std::nullopt, .decision_ = "reject"})
                .has_value());
    auto same = store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = std::nullopt, .decision_ = "reject"});
    REQUIRE(same.has_value());
    CHECK_FALSE(same->created_);
    auto other =
        store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = std::nullopt, .decision_ = "approve"});
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    auto answered =
        store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = "answer-1", .decision_ = "reject"});
    REQUIRE_FALSE(answered.has_value());
    CHECK(answered.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from gate_settlements") == 1);
  }
  SECTION("a gate that is not recorded has no outcome, and the bounds are kept") {
    auto none =
        store::put_gate_settlement(*db, "root", "writer", "phase-9.gate-9", {.answer_id_ = std::nullopt, .decision_ = "reject"});
    REQUIRE_FALSE(none.has_value());
    CHECK(none.error().code() == store::error_code::invalid_input);
    CHECK_FALSE(store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = std::nullopt, .decision_ = "Reject"})
                    .has_value());
    CHECK_FALSE(
        store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = "", .decision_ = "reject"}).has_value());
    CHECK(scalar(*db, "select count(*) from gate_settlements") == 0);
  }
}

TEST_CASE("a steering note is found again by its principal and request key", "[store][steering]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto first = store::put_steering_note(*db, "root", sample_note("note-1"));
  REQUIRE(first.has_value());
  CHECK(first->created_);
  CHECK(first->note_id_ == "note-1");

  SECTION("the same request again returns the first identifier and adds nothing") {
    auto again = store::put_steering_note(*db, "root", sample_note("note-2"));
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(again->note_id_ == "note-1");
    CHECK(again->sha256_ == first->sha256_);
    CHECK(scalar(*db, "select count(*) from steering_notes") == 1);
  }
  SECTION("another note under the same request is a conflict and adds nothing") {
    auto changed  = sample_note("note-2");
    changed.note_ = "A different note.";
    auto again    = store::put_steering_note(*db, "root", changed);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from steering_notes") == 1);
  }
  SECTION("another principal with the same key has a note of its own") {
    auto other          = sample_note("note-2");
    other.by_principal_ = "someone";
    auto added          = store::put_steering_note(*db, "root", other);
    REQUIRE(added.has_value());
    CHECK(added->created_);
    CHECK(added->note_id_ == "note-2");
    auto all = store::list_steering_notes(*db, "root");
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
  }
  SECTION("a note is read back, with its target, and only under its root") {
    auto found = store::get_steering_note(*db, "root", "note-1");
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    CHECK((*found)->content_.note_ == "Prefer the smaller change.");
    CHECK((*found)->content_.target_run_id_ == "child-run");
    CHECK((*found)->content_.by_principal_ == "local");
    CHECK((*found)->content_.request_key_ == "key-1");
    CHECK((*found)->sent_at_ms_ > 0);
    auto elsewhere = store::get_steering_note(*db, "another-root", "note-1");
    REQUIRE(elsewhere.has_value());
    CHECK_FALSE(elsewhere->has_value());
  }
  SECTION("the bounds of a note are kept") {
    auto too_long         = sample_note("note-3");
    too_long.request_key_ = "key-3";
    too_long.note_        = std::string(store::max_note_bytes + 1, 'a');
    CHECK_FALSE(store::put_steering_note(*db, "root", too_long).has_value());
    auto blank         = sample_note("note-3");
    blank.request_key_ = "key-3";
    blank.note_        = "   ";
    CHECK_FALSE(store::put_steering_note(*db, "root", blank).has_value());
    auto no_target           = sample_note("note-3");
    no_target.request_key_   = "key-3";
    no_target.target_run_id_ = "";
    CHECK_FALSE(store::put_steering_note(*db, "root", no_target).has_value());
    auto edge         = sample_note("note-3");
    edge.request_key_ = "key-3";
    edge.note_        = std::string(store::max_note_bytes, 'a');
    CHECK(store::put_steering_note(*db, "root", edge).has_value());
    CHECK(scalar(*db, "select count(*) from steering_notes") == 2);
  }
}

TEST_CASE("the canonical forms leave out what is not content", "[store][gate][steering]") {
  CHECK(store::canonical(sample_gate()) ==
        R"({"name":"review","summary":"Review the change.\nThen decide.","answers":["approve","reject"]})");
  CHECK(store::canonical(store::gate_settlement{.answer_id_ = std::nullopt, .decision_ = "reject"}) ==
        R"({"answer_id":null,"decision":"reject"})");
  CHECK(store::canonical(store::gate_settlement{.answer_id_ = "a", .decision_ = "reject"}) ==
        R"({"answer_id":"a","decision":"reject"})");
  CHECK(store::digest(sample_note("note-1")) == store::digest(sample_note("note-2")));
  CHECK(store::digest(sample_answer("answer-1")) != store::digest(sample_answer("answer-2")));
}

namespace {

auto sample_snapshot(std::string_view label = "after the build") -> store::workspace_snapshot {
  return store::workspace_snapshot{
      .label_       = std::string{label},
      .base_commit_ = std::string(40, 'a'),
      .head_        = std::string(40, 'b'),
      .files_ = {store::snapshot_file{.path_ = "NOTES.md", .status_ = 'M', .added_ = 2, .removed_ = 1},
                 store::snapshot_file{.path_ = "src/new.cpp", .status_ = '?', .added_ = 10, .removed_ = 0},
                 store::snapshot_file{.path_ = "long/path", .status_ = 'A', .added_ = 1, .removed_ = 0, .path_truncated_ = true}},
      .diff_  = "diff --git a/NOTES.md b/NOTES.md\n+added\n",
      .truncated_ = true};
}

} // namespace

TEST_CASE("a workspace snapshot is recorded and read back, and the first write wins", "[store][workspace]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_workspace_snapshot(*db, "root", "writer", "phase-1.changes-2", sample_snapshot());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->stored_.run_id_ == "root");
  CHECK(put->stored_.writer_run_id_ == "writer");
  CHECK(put->stored_.call_key_ == "phase-1.changes-2");
  CHECK(put->stored_.sha256_ == store::digest(sample_snapshot()));
  CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 1);

  auto found = store::get_workspace_snapshot(*db, "root", "writer", "phase-1.changes-2");
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  auto const& row = (*found)->content_;
  CHECK((*found)->sha256_ == put->stored_.sha256_);
  CHECK((*found)->recorded_at_ms_ == put->stored_.recorded_at_ms_);
  CHECK((*found)->recorded_at_ms_ > 0);
  CHECK(row.label_ == "after the build");
  CHECK(row.base_commit_ == std::string(40, 'a'));
  CHECK(row.head_ == std::string(40, 'b'));
  CHECK(row.diff_ == "diff --git a/NOTES.md b/NOTES.md\n+added\n");
  CHECK(row.truncated_);
  REQUIRE(row.files_.size() == 3);
  CHECK(row.files_[0].path_ == "NOTES.md");
  CHECK(row.files_[0].status_ == 'M');
  CHECK(row.files_[0].added_ == 2);
  CHECK(row.files_[0].removed_ == 1);
  CHECK_FALSE(row.files_[0].path_truncated_);
  CHECK(row.files_[1].status_ == '?');
  CHECK(row.files_[2].path_truncated_);

  SECTION("another snapshot under the key is not written, and the first comes back") {
    auto again = store::put_workspace_snapshot(*db, "root", "writer", "phase-1.changes-2", sample_snapshot("later"));
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(again->stored_.content_.label_ == "after the build");
    CHECK(again->stored_.sha256_ == put->stored_.sha256_);
    CHECK(again->stored_.recorded_at_ms_ == put->stored_.recorded_at_ms_);
    CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 1);
  }
  SECTION("a key is the root, the writer and the call's key") {
    REQUIRE(
        store::put_workspace_snapshot(*db, "root", "other-writer", "phase-1.changes-2", sample_snapshot("b")).value().created_);
    REQUIRE(store::put_workspace_snapshot(*db, "root", "writer", "phase-1.changes-4", sample_snapshot("c")).value().created_);
    REQUIRE(
        store::put_workspace_snapshot(*db, "other-root", "writer", "phase-1.changes-2", sample_snapshot("d")).value().created_);
    CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 4);
    auto all = store::list_workspace_snapshots(*db, "root", std::nullopt);
    REQUIRE(all.has_value());
    CHECK(all->size() == 3);
    auto mine = store::list_workspace_snapshots(*db, "root", std::string_view{"writer"});
    REQUIRE(mine.has_value());
    REQUIRE(mine->size() == 2);
    CHECK(mine->front().call_key_ == "phase-1.changes-2");
    auto nobody = store::list_workspace_snapshots(*db, "root", std::string_view{"nobody"});
    REQUIRE(nobody.has_value());
    CHECK(nobody->empty());
    auto elsewhere = store::get_workspace_snapshot(*db, "other-root", "writer", "phase-1.changes-4");
    REQUIRE(elsewhere.has_value());
    CHECK_FALSE(elsewhere->has_value());
  }
}

TEST_CASE("a store without the snapshot table has no snapshots", "[store][workspace]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
  }
  auto reader = store::open_reader(dir.path(), identity);
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto found = store::get_workspace_snapshot((*reader)->connection_, "root", "writer", "k");
  REQUIRE(found.has_value());
  CHECK_FALSE(found->has_value());
  auto listed = store::list_workspace_snapshots((*reader)->connection_, "root", std::nullopt);
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
}

TEST_CASE("the bounds of a snapshot are kept", "[store][workspace]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const put = [&](store::workspace_snapshot const& value, std::string_view key = "k") {
    return store::put_workspace_snapshot(*db, "root", "writer", key, value);
  };
  auto const refused = [&](auto&& change) {
    auto value = sample_snapshot();
    change(value);
    auto result = put(value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };

  CHECK(refused([](auto& v) { v.label_ = std::string(store::max_snapshot_label_bytes + 1, 'a'); }));
  CHECK(refused([](auto& v) { v.label_ = "two\nlines"; }));
  CHECK(refused([](auto& v) { v.label_ = "\xff"; }));
  CHECK(refused([](auto& v) { v.base_commit_ = "abc"; }));
  CHECK(refused([](auto& v) { v.head_ = std::string(40, 'G'); }));
  CHECK(refused([](auto& v) { v.files_.assign(store::max_snapshot_files + 1, store::snapshot_file{.path_ = "a"}); }));
  CHECK(refused([](auto& v) { v.files_.front().path_ = ""; }));
  CHECK(refused([](auto& v) { v.files_.front().path_ = std::string(store::max_snapshot_path_bytes + 1, 'p'); }));
  CHECK(refused([](auto& v) { v.files_.front().status_ = 'X'; }));
  CHECK(refused([](auto& v) { v.diff_ = std::string(store::max_snapshot_diff_bytes + 1, 'd'); }));
  CHECK(refused([](auto& v) { v.diff_ = "\xc3"; }));
  CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 0);

  // The edges are accepted: an empty label and file list, a full diff, a diff with newlines, tabs and a NUL.
  auto edge   = sample_snapshot("");
  edge.files_ = {};
  edge.diff_  = std::string(store::max_snapshot_diff_bytes, 'd');
  CHECK(put(edge, "edge-1").has_value());
  edge.diff_        = std::string{"a\tb\nc\0d\n", 8};
  auto const stored = put(edge, "edge-2");
  REQUIRE(stored.has_value());
  auto const read = store::get_workspace_snapshot(*db, "root", "writer", "edge-2");
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  CHECK((*read)->content_.diff_ == edge.diff_);

  // The identity is checked too.
  CHECK_FALSE(store::put_workspace_snapshot(*db, "", "writer", "k", sample_snapshot()).has_value());
  CHECK_FALSE(store::put_workspace_snapshot(*db, "root", "", "k", sample_snapshot()).has_value());
  CHECK_FALSE(store::put_workspace_snapshot(*db, "root", "writer", "", sample_snapshot()).has_value());
  CHECK_FALSE(store::put_workspace_snapshot(*db, "root", "writer", std::string(65, 'k'), sample_snapshot()).has_value());
  CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 2);
}

TEST_CASE("the canonical form of a snapshot is fixed", "[store][workspace]") {
  auto value   = sample_snapshot();
  value.files_ = {value.files_[0], value.files_[2]};
  CHECK(
      store::canonical(value) ==
      std::string{R"({"label":"after the build","base_commit":")"} + std::string(40, 'a') + R"(","head":")" +
          std::string(40, 'b') +
          R"(","files":[{"path":"NOTES.md","status":"M","added":2,"removed":1},{"path":"long/path","path_truncated":true,"status":"A","added":1,"removed":0}],"diff":"diff --git a/NOTES.md b/NOTES.md\n+added\n","truncated":true})");
  CHECK(store::digest(sample_snapshot("a")) != store::digest(sample_snapshot("b")));
}

// ---------------------------------------------------------------------------
// The delivery records

namespace {

auto sample_finding(std::string_view title = "The file is wrong") -> store::review_finding {
  return store::review_finding{.severity_ = "blocking",
                               .scope_    = "build",
                               .title_    = std::string{title},
                               .detail_   = "Line one.\nLine two.",
                               .path_     = "src/a.cpp",
                               .line_     = 12,
                               .lens_     = "correctness"};
}

auto sample_pull_request(std::string_view title = "Add two files") -> store::pull_request {
  return store::pull_request{.verdict_ = "done",
                             .reason_  = "every acceptance check passed and no finding blocks",
                             .title_   = std::string{title},
                             .body_    = "## Summary\nAdd two files.\n\n## Files changed\n- one.txt\n",
                             .branch_  = "feat/chain",
                             .head_    = std::string(40, 'c')};
}

auto sample_request(std::string_view prompt = "Add two files.") -> store::delivery_request {
  return store::delivery_request{.prompt_             = std::string{prompt},
                                 .spec_path_          = "docs/spec.md",
                                 .branch_             = "feat/chain",
                                 .shape_name_         = "baseline",
                                 .max_rounds_         = 2,
                                 .fix_rounds_         = 1,
                                 .attempt_budget_     = 4096,
                                 .budget_micro_usd_   = 2'500'000,
                                 .max_call_micro_usd_ = 500'000,
                                 .lenses_             = {"correctness", "risk"},
                                 .block_on_major_     = true};
}

auto sample_review(std::string_view summary = "Two findings.") -> store::review {
  auto minor = store::review_finding{.severity_ = "minor",
                                     .scope_    = "build",
                                     .title_    = "Naming",
                                     .detail_   = "A name.",
                                     .path_     = std::nullopt,
                                     .line_     = std::nullopt,
                                     .lens_     = std::nullopt};
  return store::review{.actor_         = "centurion-delivery-review@1",
                       .summary_       = std::string{summary},
                       .lenses_        = {"correctness", "risk"},
                       .truncated_     = true,
                       .files_changed_ = 3,
                       .findings_      = {sample_finding(), minor}};
}

auto sample_decision(std::string_view action = "rework_build") -> store::decision {
  auto value = store::decision{
      .action_     = std::string{action},
      .reason_     = "an acceptance check failed: files-exist",
      .blocking_   = 1,
      .acceptance_ = {{"build", true}, {"files-exist", false}},
      .steps_      = {{"one", true, std::string(40, 'd'), std::nullopt}, {"two", false, std::nullopt, "checks_failed"}},
      .rework_     = std::nullopt};
  if (action != "done" && action != "escalate") {
    value.rework_ = store::rework{.summary_ = "two checks failed", .findings_ = {sample_finding()}};
  }
  return value;
}

} // namespace

TEST_CASE("a pull request is recorded once per writer and read back", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_pull_request(*db, "root", "writer", sample_pull_request());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->sha256_ == store::digest(sample_pull_request()));

  auto listed = store::list_pull_requests(*db, "root", std::nullopt);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  auto const& row = listed->front();
  CHECK(row.run_id_ == "root");
  CHECK(row.writer_run_id_ == "writer");
  CHECK(row.sha256_ == put->sha256_);
  CHECK(row.recorded_at_ms_ > 0);
  CHECK(row.content_.verdict_ == "done");
  CHECK(row.content_.title_ == "Add two files");
  CHECK(row.content_.body_ == sample_pull_request().body_);
  CHECK(row.content_.branch_ == "feat/chain");
  CHECK(row.content_.head_ == std::optional<std::string>{std::string(40, 'c')});

  SECTION("the same pull request again changes nothing, and another is a conflict") {
    auto again = store::put_pull_request(*db, "root", "writer", sample_pull_request());
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    auto other = store::put_pull_request(*db, "root", "writer", sample_pull_request("Another title"));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from pull_requests") == 1);
    CHECK(scalar(*db, "select recorded_at_ms from pull_requests") == row.recorded_at_ms_);
  }
  SECTION("two writers under one root do not collide, and a pull request may have no head") {
    auto headless  = sample_pull_request("Second");
    headless.head_ = std::nullopt;
    REQUIRE(store::put_pull_request(*db, "root", "other-writer", headless).value().created_);
    REQUIRE(store::put_pull_request(*db, "other-root", "writer", sample_pull_request("Third")).value().created_);
    auto all = store::list_pull_requests(*db, "root", std::nullopt);
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
    auto mine = store::list_pull_requests(*db, "root", std::string_view{"other-writer"});
    REQUIRE(mine.has_value());
    REQUIRE(mine->size() == 1);
    CHECK_FALSE(mine->front().content_.head_.has_value());
    CHECK(scalar(*db, "select count(*) from pull_requests where head is null") == 1);
  }
}

TEST_CASE("a pull request that breaks the bounds is refused and writes nothing", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refused = [&](auto&& change) {
    auto value = sample_pull_request();
    change(value);
    auto result = store::put_pull_request(*db, "root", "writer", value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };
  CHECK(refused([](auto& v) { v.verdict_ = "maybe"; }));
  CHECK(refused([](auto& v) { v.title_ = ""; }));
  CHECK(refused([](auto& v) { v.title_ = "two\nlines"; }));
  CHECK(refused([](auto& v) { v.title_ = std::string(store::max_pull_request_title_bytes + 1, 't'); }));
  CHECK(refused([](auto& v) { v.body_ = ""; }));
  CHECK(refused([](auto& v) { v.body_ = std::string(store::max_pull_request_body_bytes + 1, 'b'); }));
  CHECK(refused([](auto& v) { v.body_ = "bad \x01 byte"; }));
  CHECK(refused([](auto& v) { v.reason_ = std::string(store::max_delivery_reason_bytes + 1, 'r'); }));
  CHECK(refused([](auto& v) { v.branch_ = ""; }));
  CHECK(refused([](auto& v) { v.head_ = "abc"; }));
  CHECK(scalar(*db, "select count(*) from pull_requests") == 0);

  // The edges are accepted: an empty reason, a full body, an escalated verdict.
  auto edge     = sample_pull_request();
  edge.reason_  = "";
  edge.body_    = std::string(store::max_pull_request_body_bytes, 'b');
  edge.verdict_ = "escalated";
  CHECK(store::put_pull_request(*db, "root", "writer", edge).has_value());
  CHECK_FALSE(store::put_pull_request(*db, "", "writer", edge).has_value());
  CHECK_FALSE(store::put_pull_request(*db, "root", "", edge).has_value());
}

TEST_CASE("a delivery request is recorded once per writer and read back", "[store][delivery][request]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_delivery_request(*db, "root", "writer", sample_request());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->sha256_ == store::digest(sample_request()));

  auto listed = store::list_delivery_requests(*db, "root", std::nullopt);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  auto const& row = listed->front();
  CHECK(row.run_id_ == "root");
  CHECK(row.writer_run_id_ == "writer");
  CHECK(row.sha256_ == put->sha256_);
  CHECK(row.recorded_at_ms_ > 0);
  CHECK(row.content_.prompt_ == "Add two files.");
  CHECK(row.content_.spec_path_ == "docs/spec.md");
  CHECK(row.content_.branch_ == "feat/chain");
  CHECK(row.content_.shape_name_ == "baseline");
  CHECK(row.content_.max_rounds_ == 2);
  CHECK(row.content_.fix_rounds_ == 1);
  CHECK(row.content_.attempt_budget_ == 4096);
  CHECK(row.content_.budget_micro_usd_ == 2'500'000);
  CHECK(row.content_.max_call_micro_usd_ == 500'000);
  CHECK(row.content_.lenses_ == std::vector<std::string>{"correctness", "risk"});
  CHECK(row.content_.block_on_major_);

  SECTION("the same request again changes nothing, and another is a conflict") {
    auto again = store::put_delivery_request(*db, "root", "writer", sample_request());
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    auto other = store::put_delivery_request(*db, "root", "writer", sample_request("Another task."));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from delivery_requests") == 1);
    CHECK(scalar(*db, "select recorded_at_ms from delivery_requests") == row.recorded_at_ms_);
  }
  SECTION("two writers under one root do not collide") {
    REQUIRE(store::put_delivery_request(*db, "root", "other-writer", sample_request("Second.")).value().created_);
    auto all = store::list_delivery_requests(*db, "root", std::nullopt);
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
    auto mine = store::list_delivery_requests(*db, "root", std::string_view{"other-writer"});
    REQUIRE(mine.has_value());
    REQUIRE(mine->size() == 1);
    CHECK(mine->front().content_.prompt_ == "Second.");
  }
  SECTION("a request is a record of its own and refers to no run of the engine") {
    CHECK(scalar(*db, "select count(*) from pragma_foreign_key_list('delivery_requests')") == 0);
  }
}

TEST_CASE("a delivery request records the revisions limit the run was started with", "[store][delivery][request]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  // The spec gate's limit is a limit of the request like max_rounds, so the row holds it.
  CHECK(scalar(*db, "select count(*) from pragma_table_info('delivery_requests') where name = 'max_revisions'") == 1);
  REQUIRE(store::put_delivery_request(*db, "root", "writer", sample_request()).has_value());
  CHECK(scalar(*db, "select count(*) from delivery_requests where max_revisions = 3") == 1);
  CHECK(store::canonical(sample_request()).contains(R"("fix_rounds":1,"max_revisions":3,"attempt_budget")"));

  // Another value round-trips; a replay with it changes nothing and a different limit under the key is a conflict.
  auto five           = sample_request();
  five.max_revisions_ = 5;
  REQUIRE(store::put_delivery_request(*db, "root", "five", five).value().created_);
  auto listed = store::list_delivery_requests(*db, "root", std::string_view{"five"});
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK(listed->front().content_.max_revisions_ == 5);
  CHECK(listed->front().sha256_ == store::digest(five));
  CHECK_FALSE(store::put_delivery_request(*db, "root", "five", five).value().created_);
  auto other = store::put_delivery_request(*db, "root", "five", sample_request());
  REQUIRE_FALSE(other.has_value());
  CHECK(other.error().code() == store::error_code::record_conflict);
  CHECK(scalar(*db, "select max_revisions from delivery_requests where writer_run_id = 'five'") == 5);
}

TEST_CASE("a delivery request that breaks the bounds is refused and writes nothing", "[store][delivery][request]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refused = [&](auto&& change) {
    auto value = sample_request();
    change(value);
    auto result = store::put_delivery_request(*db, "root", "writer", value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };
  CHECK(refused([](auto& v) { v.prompt_ = ""; }));
  CHECK(refused([](auto& v) { v.prompt_ = std::string(store::max_request_prompt_bytes + 1, 'p'); }));
  CHECK(refused([](auto& v) { v.prompt_ = "bad \x01 byte"; }));
  CHECK(refused([](auto& v) { v.spec_path_ = ""; }));
  CHECK(refused([](auto& v) { v.spec_path_ = std::string(store::max_request_path_bytes + 1, 's'); }));
  CHECK(refused([](auto& v) { v.branch_ = ""; }));
  CHECK(refused([](auto& v) { v.shape_name_ = "two\nlines"; }));
  CHECK(refused([](auto& v) { v.shape_name_ = std::string(store::max_request_shape_bytes + 1, 'n'); }));
  CHECK(refused([](auto& v) { v.max_rounds_ = 0; }));
  CHECK(refused([](auto& v) { v.max_rounds_ = 6; }));
  CHECK(refused([](auto& v) { v.fix_rounds_ = -1; }));
  CHECK(refused([](auto& v) { v.fix_rounds_ = 4; }));
  CHECK(refused([](auto& v) { v.max_revisions_ = -1; }));
  CHECK(refused([](auto& v) { v.max_revisions_ = 9; }));
  CHECK(refused([](auto& v) { v.attempt_budget_ = 0; }));
  CHECK(refused([](auto& v) { v.attempt_budget_ = 4097; }));
  CHECK(refused([](auto& v) { v.budget_micro_usd_ = 0; }));
  CHECK(refused([](auto& v) { v.budget_micro_usd_ = store::max_request_budget_micro_usd + 1; }));
  CHECK(refused([](auto& v) { v.max_call_micro_usd_ = 0; }));
  CHECK(refused([](auto& v) { v.max_call_micro_usd_ = store::max_request_call_micro_usd + 1; }));
  CHECK(refused([](auto& v) { v.lenses_ = {}; }));
  CHECK(refused([](auto& v) { v.lenses_ = {"a", "b", "c", "d"}; }));
  CHECK(refused([](auto& v) { v.lenses_ = {""}; }));
  CHECK(scalar(*db, "select count(*) from delivery_requests") == 0);

  // The edges are accepted: the fullest prompt, the loosest limits.
  auto edge                = sample_request();
  edge.prompt_             = std::string(store::max_request_prompt_bytes, 'p');
  edge.max_rounds_         = 5;
  edge.fix_rounds_         = 0;
  edge.max_revisions_      = 8;
  edge.budget_micro_usd_   = store::max_request_budget_micro_usd;
  edge.max_call_micro_usd_ = store::max_request_call_micro_usd;
  edge.lenses_             = {"correctness"};
  CHECK(store::put_delivery_request(*db, "root", "writer", edge).has_value());
  CHECK_FALSE(store::put_delivery_request(*db, "", "writer", edge).has_value());
  CHECK_FALSE(store::put_delivery_request(*db, "root", "", edge).has_value());
}

TEST_CASE("a review is recorded with its findings in order and read back", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_review(*db, "root", "writer", 2, sample_review());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(scalar(*db, "select count(*) from reviews") == 1);
  CHECK(scalar(*db, "select count(*) from review_findings") == 2);

  auto listed = store::list_reviews(*db, "root", std::nullopt, std::nullopt);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  auto const& row = listed->front();
  CHECK(row.round_ == 2);
  CHECK(row.sha256_ == put->sha256_);
  CHECK(row.content_.actor_ == "centurion-delivery-review@1");
  CHECK(row.content_.summary_ == "Two findings.");
  CHECK(row.content_.lenses_ == std::vector<std::string>{"correctness", "risk"});
  CHECK(row.content_.truncated_);
  CHECK(row.content_.files_changed_ == std::optional<std::int64_t>{3});
  REQUIRE(row.content_.findings_.size() == 2);
  CHECK(row.content_.findings_[0].title_ == "The file is wrong");
  CHECK(row.content_.findings_[0].detail_ == "Line one.\nLine two.");
  CHECK(row.content_.findings_[0].path_ == std::optional<std::string>{"src/a.cpp"});
  CHECK(row.content_.findings_[0].line_ == std::optional<std::int64_t>{12});
  CHECK(row.content_.findings_[0].lens_ == std::optional<std::string>{"correctness"});
  CHECK(row.content_.findings_[1].title_ == "Naming");
  CHECK_FALSE(row.content_.findings_[1].path_.has_value());
  CHECK_FALSE(row.content_.findings_[1].line_.has_value());
  CHECK_FALSE(row.content_.findings_[1].lens_.has_value());

  SECTION("the same review again changes nothing, and another is a conflict that leaves the rows") {
    CHECK_FALSE(store::put_review(*db, "root", "writer", 2, sample_review()).value().created_);
    auto other = store::put_review(*db, "root", "writer", 2, sample_review("Other summary."));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from review_findings") == 2);
  }
  SECTION("a key is the root, the writer and the round, and a review may have no files count") {
    auto synthesized           = sample_review("No review: a step failed after its fix passes.");
    synthesized.files_changed_ = std::nullopt;
    synthesized.lenses_        = {};
    synthesized.findings_      = {};
    REQUIRE(store::put_review(*db, "root", "writer", 1, synthesized).value().created_);
    REQUIRE(store::put_review(*db, "root", "other-writer", 2, sample_review()).value().created_);
    CHECK(scalar(*db, "select count(*) from review_findings") == 4);
    auto all = store::list_reviews(*db, "root", std::nullopt, std::nullopt);
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 3);
    CHECK(all->front().round_ == 1);
    CHECK_FALSE(all->front().content_.files_changed_.has_value());
    CHECK(all->front().content_.findings_.empty());
    auto second = store::list_reviews(*db, "root", std::string_view{"writer"}, 2);
    REQUIRE(second.has_value());
    REQUIRE(second->size() == 1);
    CHECK(second->front().writer_run_id_ == "writer");
    auto nobody = store::list_reviews(*db, "root", std::string_view{"nobody"}, std::nullopt);
    REQUIRE(nobody.has_value());
    CHECK(nobody->empty());
  }
  SECTION("deleting a review removes its findings") {
    run(*db, "delete from reviews");
    CHECK(scalar(*db, "select count(*) from review_findings") == 0);
  }
}

TEST_CASE("a review that breaks the bounds is refused and writes nothing", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refused = [&](auto&& change, std::int64_t round = 1) {
    auto value = sample_review();
    change(value);
    auto result = store::put_review(*db, "root", "writer", round, value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };
  CHECK(refused([](auto& v) { v.actor_ = "x"; }));
  CHECK(refused([](auto& v) { v.summary_ = ""; }));
  CHECK(refused([](auto& v) { v.lenses_ = {"a", "b", "c", "d"}; }));
  CHECK(refused([](auto& v) { v.files_changed_ = -1; }));
  CHECK(refused([](auto& v) { v.findings_.assign(store::max_findings + 1, sample_finding()); }));
  CHECK(refused([](auto& v) { v.findings_[0].severity_ = "fatal"; }));
  CHECK(refused([](auto& v) { v.findings_[0].scope_ = "elsewhere"; }));
  CHECK(refused([](auto& v) { v.findings_[0].title_ = "two\nlines"; }));
  CHECK(refused([](auto& v) { v.findings_[0].detail_ = std::string(2001, 'd'); }));
  CHECK(refused([](auto& v) { v.findings_[0].line_ = 0; }));
  CHECK(refused([](auto& v) { v.findings_[0].path_ = std::string(257, 'p'); }));
  CHECK(refused([](auto&) {}, 0));
  CHECK(refused([](auto&) {}, store::max_round + 1));
  CHECK(scalar(*db, "select count(*) from reviews") == 0);
  CHECK(scalar(*db, "select count(*) from review_findings") == 0);

  // A full list of findings is accepted.
  auto full      = sample_review();
  full.findings_ = std::vector<store::review_finding>(store::max_findings, sample_finding());
  CHECK(store::put_review(*db, "root", "writer", store::max_round, full).has_value());
  CHECK(scalar(*db, "select count(*) from review_findings") == static_cast<std::int64_t>(store::max_findings));
}

TEST_CASE("a decision keeps every acceptance check and step outcome, and the findings sent back", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_decision(*db, "root", "writer", 1, sample_decision());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  auto listed = store::list_decisions(*db, "root", std::nullopt, std::nullopt);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  auto const& row = listed->front();
  CHECK(row.round_ == 1);
  CHECK(row.sha256_ == put->sha256_);
  CHECK(row.content_.action_ == "rework_build");
  CHECK(row.content_.reason_ == "an acceptance check failed: files-exist");
  CHECK(row.content_.blocking_ == 1);
  REQUIRE(row.content_.acceptance_.size() == 2);
  CHECK(row.content_.acceptance_[0].name_ == "build");
  CHECK(row.content_.acceptance_[0].passed_);
  CHECK(row.content_.acceptance_[1].name_ == "files-exist");
  CHECK_FALSE(row.content_.acceptance_[1].passed_);
  REQUIRE(row.content_.steps_.size() == 2);
  CHECK(row.content_.steps_[0].commit_ == std::optional<std::string>{std::string(40, 'd')});
  CHECK_FALSE(row.content_.steps_[0].failure_.has_value());
  CHECK_FALSE(row.content_.steps_[1].passed_);
  CHECK_FALSE(row.content_.steps_[1].commit_.has_value());
  CHECK(row.content_.steps_[1].failure_ == std::optional<std::string>{"checks_failed"});
  REQUIRE(row.content_.rework_.has_value());
  CHECK(row.content_.rework_->summary_ == "two checks failed");
  REQUIRE(row.content_.rework_->findings_.size() == 1);
  CHECK(row.content_.rework_->findings_[0].title_ == "The file is wrong");

  SECTION("the same decision again changes nothing, and another is a conflict") {
    CHECK_FALSE(store::put_decision(*db, "root", "writer", 1, sample_decision()).value().created_);
    auto other = store::put_decision(*db, "root", "writer", 1, sample_decision("rework_plan"));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from decisions") == 1);
  }
  SECTION("an escalation before the decide stage is a decision with nothing sent back") {
    auto escalation        = sample_decision("escalate");
    escalation.blocking_   = 0;
    escalation.acceptance_ = {};
    escalation.steps_      = {};
    REQUIRE(store::put_decision(*db, "root", "writer", 2, escalation).value().created_);
    REQUIRE(store::put_decision(*db, "root", "other-writer", 2, escalation).value().created_);
    CHECK(scalar(*db, "select count(*) from decisions where rework_json is null") == 2);
    auto second = store::list_decisions(*db, "root", std::string_view{"writer"}, 2);
    REQUIRE(second.has_value());
    REQUIRE(second->size() == 1);
    CHECK(second->front().content_.action_ == "escalate");
    CHECK(second->front().content_.acceptance_.empty());
    CHECK_FALSE(second->front().content_.rework_.has_value());
  }
}

TEST_CASE("a decision that breaks the bounds is refused and writes nothing", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refused = [&](auto&& change) {
    auto value = sample_decision();
    change(value);
    auto result = store::put_decision(*db, "root", "writer", 1, value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };
  CHECK(refused([](auto& v) { v.action_ = "retry"; }));
  CHECK(refused([](auto& v) { v.reason_ = ""; }));
  CHECK(refused([](auto& v) { v.reason_ = std::string(store::max_delivery_reason_bytes + 1, 'r'); }));
  CHECK(refused([](auto& v) { v.blocking_ = -1; }));
  CHECK(refused([](auto& v) { v.blocking_ = 65; }));
  CHECK(refused([](auto& v) { v.acceptance_.assign(store::max_acceptance_checks + 1, store::check_outcome{"c", true}); }));
  CHECK(refused([](auto& v) { v.acceptance_[0].name_ = ""; }));
  CHECK(refused([](auto& v) {
    v.steps_.assign(store::max_decision_steps + 1, store::step_outcome{"s", false, std::nullopt, std::nullopt});
  }));
  CHECK(refused([](auto& v) { v.steps_[0].id_ = ""; }));
  CHECK(refused([](auto& v) { v.steps_[0].commit_ = std::string(65, 'c'); }));
  CHECK(refused([](auto& v) { v.rework_->findings_.clear(); }));
  CHECK(refused([](auto& v) { v.rework_->summary_ = ""; }));
  CHECK(refused([](auto& v) { v.rework_->findings_[0].severity_ = "fatal"; }));
  CHECK(scalar(*db, "select count(*) from decisions") == 0);
  // A round outside 1 to 99 is refused too.
  CHECK_FALSE(store::put_decision(*db, "root", "writer", 0, sample_decision()).has_value());
  CHECK_FALSE(store::put_decision(*db, "root", "writer", store::max_round + 1, sample_decision()).has_value());
}

TEST_CASE("the writers of the delivery records are listed in the order they first wrote", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto none = store::list_delivery_writers(*db, "root");
  REQUIRE(none.has_value());
  CHECK(none->empty());
  REQUIRE(store::put_decision(*db, "root", "w-b", 1, sample_decision("done")).has_value());
  REQUIRE(store::put_pull_request(*db, "root", "w-a", sample_pull_request()).has_value());
  REQUIRE(store::put_delivery_request(*db, "root", "w-d", sample_request()).has_value());
  run(*db, "update decisions set recorded_at_ms = 1");
  run(*db, "update pull_requests set recorded_at_ms = 2");
  run(*db, "update delivery_requests set recorded_at_ms = 3");
  REQUIRE(store::put_review(*db, "root", "w-b", 1, sample_review()).has_value());
  REQUIRE(store::put_review(*db, "other", "w-c", 1, sample_review()).has_value());
  auto writers = store::list_delivery_writers(*db, "root");
  REQUIRE(writers.has_value());
  CHECK(*writers == std::vector<std::string>{"w-b", "w-a", "w-d"});
}

TEST_CASE("a store without the delivery tables has no delivery records", "[store][delivery]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
  }
  auto reader = store::open_reader(dir.path(), identity);
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto& connection = (*reader)->connection_;
  CHECK(store::list_delivery_requests(connection, "root", std::nullopt).value().empty());
  CHECK(store::list_pull_requests(connection, "root", std::nullopt).value().empty());
  CHECK(store::list_reviews(connection, "root", std::nullopt, std::nullopt).value().empty());
  CHECK(store::list_decisions(connection, "root", std::nullopt, std::nullopt).value().empty());
  CHECK(store::list_delivery_writers(connection, "root").value().empty());
}

TEST_CASE("the canonical forms of the delivery records are fixed", "[store][delivery]") {
  auto request  = sample_pull_request();
  request.head_ = std::nullopt;
  CHECK(
      store::canonical(request) ==
      R"({"verdict":"done","reason":"every acceptance check passed and no finding blocks","title":"Add two files","body":"## Summary\nAdd two files.\n\n## Files changed\n- one.txt\n","branch":"feat/chain"})");
  CHECK(
      store::canonical(sample_request()) ==
      R"({"prompt":"Add two files.","spec_path":"docs/spec.md","branch":"feat/chain","shape_name":"baseline","max_rounds":2,"fix_rounds":1,"max_revisions":3,"attempt_budget":4096,"budget_micro_usd":2500000,"max_call_micro_usd":500000,"lenses":["correctness","risk"],"block_on_major":true})");
  CHECK(store::digest(sample_request("a")) != store::digest(sample_request("b")));
  CHECK(store::digest(sample_pull_request("a")) != store::digest(sample_pull_request("b")));
  CHECK(
      store::canonical(sample_decision("done")) ==
      R"({"action":"done","reason":"an acceptance check failed: files-exist","blocking":1,"acceptance":[{"name":"build","passed":true},{"name":"files-exist","passed":false}],"steps":[{"id":"one","passed":true,"commit":")" +
          std::string(40, 'd') + R"("},{"id":"two","passed":false,"failure":"checks_failed"}]})");
  CHECK(store::digest(sample_review("a")) != store::digest(sample_review("b")));
  CHECK(store::digest(sample_decision("rework_build")) != store::digest(sample_decision("rework_plan")));
}
// ---------------------------------------------------------------------------
// The spec record

TEST_CASE("a comment batch is recorded as its canonical form and read back from its rows", "[store][spec][batch]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch();

  auto put = put_batch(db, "root", "conductor-1", batch);
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->batch_id_ == batch.batch_id_);

  auto read = store::get_spec_batch(db, "root", "conductor-1", batch.batch_id_);
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  auto const& stored = **read;
  CHECK(stored.run_id_ == "root");
  CHECK(stored.conductor_run_id_ == "conductor-1");
  CHECK(stored.sent_at_ms_ > 0);
  CHECK(stored.canonical_ == store::canonical(batch));
  CHECK(store::canonical(stored.content_) == store::canonical(batch));
  CHECK(stored.content_.batch_id_ == batch.batch_id_);
  CHECK(stored.content_.gate_run_id_ == "conductor-1");
  CHECK(stored.content_.gate_key_ == "phase-0.gate-1");
  CHECK(stored.content_.by_claimed_ == "alice");
  REQUIRE(stored.content_.comments_.size() == 3);
  CHECK(stored.content_.comments_[0].id_ == "c1");
  CHECK(stored.content_.comments_[0].requirement_id_ == std::optional<std::string>{"R12"});
  CHECK(stored.content_.comments_[0].replacement_ == std::optional<std::string>{"better two\nbetter three"});
  CHECK(stored.content_.comments_[1].text_.empty());
  CHECK_FALSE(stored.content_.comments_[1].replacement_.has_value());
  CHECK_FALSE(stored.content_.comments_[2].requirement_id_.has_value());
  CHECK(scalar(db, "select count(*) from spec_comments") == 3);
  CHECK(scalar(db, "select comment_count from spec_batches") == 3);
}

TEST_CASE("the canonical form is compact, sorted by key, and the identifier is the digest of it without the identifier",
          "[store][spec][batch]") {
  auto const batch = sample_batch();
  auto const text  = store::canonical(batch);
  auto const bare  = store::canonical_without_id(batch);
  CHECK(text.starts_with(std::format(R"({{"actor_kind":"person","batch_id":"{}","blob":"{}","by_claimed":"alice","comments":[{{)",
                                     batch.batch_id_, blob_of('a'))));
  CHECK(text.contains(R"("id":"c1","kind":"replace","lines":{"end":3,"start":2},"quote":"line two\nline three",)"));
  CHECK(text.contains(R"("replacement":"better two\nbetter three","requirement_id":"R12","text":"Say it better."})"));
  CHECK(text.ends_with(R"("gate_key":"phase-0.gate-1","gate_run_id":"conductor-1","spec_path":"docs/spec.md","version":1})"));
  CHECK_FALSE(bare.contains("batch_id"));
  CHECK(bare.starts_with(R"({"actor_kind":"person","blob":")"));
  CHECK(batch.batch_id_ == store::batch_id(batch));
  CHECK(batch.batch_id_.size() == 64);
  CHECK(std::ranges::all_of(batch.batch_id_, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }));
  CHECK(text.size() < store::max_batch_bytes);

  auto changed = sample_batch();
  changed.comments_[2].text_ += " Really?";
  CHECK(store::batch_id(changed) != batch.batch_id_);
  CHECK(store::batch_id(sample_batch("2")) != batch.batch_id_);
  CHECK(store::batch_id(sample_batch("1", 'b')) != batch.batch_id_);
  CHECK(store::batch_id(sample_batch("1", 'a', "conductor-2")) != batch.batch_id_);
  CHECK(store::batch_id(sample_batch()) == batch.batch_id_);
}

TEST_CASE("an identical batch repeated is a no-op", "[store][spec][batch]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch();
  REQUIRE(put_batch(db, "root", "conductor-1", batch).has_value());
  auto const sent = scalar(db, "select sent_at_ms from spec_batches");
  std::this_thread::sleep_for(std::chrono::milliseconds{15});

  auto again = put_batch(db, "root", "conductor-1", batch);
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  CHECK(scalar(db, "select count(*) from spec_batches") == 1);
  CHECK(scalar(db, "select count(*) from spec_comments") == 3);
  CHECK(scalar(db, "select sent_at_ms from spec_batches") == sent);

  auto other = store::open_writer(dir.path(), identity);
  REQUIRE(other.has_value());
  auto third = put_batch(*other, "root", "conductor-1", batch);
  REQUIRE(third.has_value());
  CHECK_FALSE(third->created_);
}

TEST_CASE("a batch is recorded for the conductor that opened its gate, and another root run's record is its own",
          "[store][spec][batch]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch();
  REQUIRE(put_batch(db, "root", "conductor-1", batch).has_value());

  // The conductor is the run that opens the gate: the same batch for another conductor is refused, and nothing is written.
  auto elsewhere = store::put_spec_batch(db, "root", "conductor-2", batch);
  REQUIRE_FALSE(elsewhere.has_value());
  CHECK(elsewhere.error().code() == store::error_code::invalid_input);
  CHECK(scalar(db, "select count(*) from spec_batches") == 1);

  // The same batch under another root run is a record of its own, which names that root's gate.
  auto other_root = put_batch(db, "root-2", "conductor-1", batch);
  REQUIRE(other_root.has_value());
  CHECK(other_root->created_);
  CHECK(scalar(db, "select count(*) from spec_batches") == 2);
}

TEST_CASE("a batch answers a gate the store records: a missing gate row refuses it and a foreign key holds it",
          "[store][spec][batch]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch();

  auto missing = store::put_spec_batch(db, "root", "conductor-1", batch);
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == store::error_code::invalid_input);
  CHECK(missing.error().message().contains("phase-0.gate-1"));
  CHECK(scalar(db, "select count(*) from spec_batches") == 0);
  CHECK(scalar(db, "select count(*) from spec_comments") == 0);

  // The gate of another root, of another run or of another key is not the batch's gate.
  REQUIRE(store::put_gate(db, "other-root", "conductor-1", "phase-0.gate-1",
                          store::gate{.name_ = "spec", .summary_ = "x", .answers_ = {"approve", "reject", "revise"}})
              .has_value());
  REQUIRE(store::put_gate(db, "root", "conductor-1", "phase-0.gate-2",
                          store::gate{.name_ = "spec", .summary_ = "x", .answers_ = {"approve", "reject", "revise"}})
              .has_value());
  CHECK_FALSE(store::put_spec_batch(db, "root", "conductor-1", batch).has_value());

  // The foreign key is the store's own: a row written around the writer is refused by the database.
  auto* const connection = db.native_handle();
  auto const  forged     = std::format(
      "insert into spec_batches (run_id, batch_id, conductor_run_id, gate_run_id, gate_key, spec_path, blob, actor_kind, "
      "by_claimed, comment_count, canonical, sent_at_ms) values ('root', '{}', 'conductor-1', 'conductor-1', 'phase-0.gate-1', "
      "'docs/spec.md', '{}', 'person', 'alice', 1, '{{}}', 1)",
      batch.batch_id_, blob_of('a'));
  CHECK(sqlite3_exec(connection, forged.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK);
  REQUIRE(put_batch(db, "root", "conductor-1", batch).has_value());
  CHECK(scalar(db, "select count(*) from spec_batches") == 1);
}

TEST_CASE("a batch whose identifier is not the digest of its content is refused", "[store][spec][batch]") {
  directory const dir;
  auto            db = opened(dir);
  SECTION("a changed comment under the old identifier") {
    auto batch               = sample_batch();
    batch.comments_[0].text_ = "Another text.";
    auto put                 = put_batch(db, "root", "conductor-1", batch);
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code() == store::error_code::invalid_input);
  }
  SECTION("no identifier") {
    auto batch      = sample_batch();
    batch.batch_id_ = "";
    CHECK(put_batch(db, "root", "conductor-1", batch).error().code() == store::error_code::invalid_input);
  }
  SECTION("an identifier that is not hexadecimal") {
    auto batch      = sample_batch();
    batch.batch_id_ = std::string(64, 'Z');
    CHECK(put_batch(db, "root", "conductor-1", batch).error().code() == store::error_code::invalid_input);
  }
  CHECK(scalar(db, "select count(*) from spec_batches") == 0);
  CHECK(scalar(db, "select count(*) from spec_comments") == 0);
}

TEST_CASE("a batch outside the bounds writes nothing", "[store][spec][batch]") {
  directory const dir;
  auto            db     = opened(dir);
  auto const      refuse = [&](store::spec_batch const& candidate, std::string_view why) {
    INFO(why);
    auto put = put_batch(db, "root", "conductor-1", with_id(candidate));
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code() == store::error_code::invalid_input);
    CHECK(scalar(db, "select count(*) from spec_batches") == 0);
    CHECK(scalar(db, "select count(*) from spec_comments") == 0);
  };
  auto batch = sample_batch();
  batch.comments_.clear();
  refuse(batch, "no comments");
  batch = sample_batch();
  batch.comments_.assign(65, store::spec_comment{batch.comments_[2]});
  for (auto index = 0uz; index < batch.comments_.size(); ++index) {
    batch.comments_[index].id_ = std::format("c{}", index);
  }
  refuse(batch, "65 comments");
  batch                  = sample_batch();
  batch.comments_[1].id_ = "c1";
  refuse(batch, "a repeated comment id");
  batch                  = sample_batch();
  batch.comments_[0].id_ = "C1";
  refuse(batch, "an uppercase comment id");
  batch                  = sample_batch();
  batch.comments_[0].id_ = std::string(33, 'c');
  refuse(batch, "a comment id of 33 bytes");
  batch                    = sample_batch();
  batch.comments_[0].kind_ = "edit";
  refuse(batch, "an unknown kind");
  batch                         = sample_batch();
  batch.comments_[0].last_line_ = 1;
  refuse(batch, "a range that ends before it starts");
  batch                          = sample_batch();
  batch.comments_[0].first_line_ = 0;
  refuse(batch, "line 0");
  batch                         = sample_batch();
  batch.comments_[0].last_line_ = store::max_spec_line + 1;
  refuse(batch, "a line past the limit");
  batch                           = sample_batch();
  batch.comments_[0].replacement_ = std::nullopt;
  refuse(batch, "a replace without a replacement");
  batch                           = sample_batch();
  batch.comments_[2].replacement_ = "x";
  refuse(batch, "a replacement on a remark");
  batch                           = sample_batch();
  batch.comments_[1].replacement_ = "x";
  refuse(batch, "a replacement on a delete");
  batch                           = sample_batch();
  batch.comments_[0].replacement_ = "";
  refuse(batch, "an empty replacement");
  batch                           = sample_batch();
  batch.comments_[0].replacement_ = std::string(store::max_replacement_bytes + 1, 'r');
  refuse(batch, "a replacement over 4 KiB");
  batch                    = sample_batch();
  batch.comments_[2].text_ = "";
  refuse(batch, "an empty remark");
  batch                    = sample_batch();
  batch.comments_[1].text_ = "   ";
  refuse(batch, "a blank delete text");
  batch                    = sample_batch();
  batch.comments_[2].text_ = std::string(store::max_comment_text_bytes + 1, 't');
  refuse(batch, "a text over 2 KiB");
  batch                    = sample_batch();
  batch.comments_[2].text_ = "bell\a";
  refuse(batch, "a control character");
  batch                    = sample_batch();
  batch.comments_[2].text_ = "\xff\xfe";
  refuse(batch, "text that is not UTF-8");
  batch                     = sample_batch();
  batch.comments_[2].quote_ = std::string(store::max_quote_bytes + 1, 'q');
  refuse(batch, "a quote over 2 KiB");
  batch                     = sample_batch();
  batch.comments_[2].quote_ = std::string("a\0b", 3);
  refuse(batch, "a NUL in a quote");
  batch                              = sample_batch();
  batch.comments_[2].requirement_id_ = "R 1";
  refuse(batch, "a requirement id with a space");
  batch                              = sample_batch();
  batch.comments_[2].requirement_id_ = std::string(65, 'R');
  refuse(batch, "a requirement id of 65 bytes");
  batch             = sample_batch();
  batch.actor_kind_ = "robot";
  refuse(batch, "an actor kind");
  batch             = sample_batch();
  batch.by_claimed_ = "two\nlines";
  refuse(batch, "a claimed principal on two lines");
  batch             = sample_batch();
  batch.by_claimed_ = std::string(129, 'a');
  refuse(batch, "a claimed principal over 128 bytes");
  batch              = sample_batch();
  batch.gate_run_id_ = "";
  refuse(batch, "no gate run");
  batch           = sample_batch();
  batch.gate_key_ = "";
  refuse(batch, "no gate key");
  batch           = sample_batch();
  batch.gate_key_ = std::string(65, 'k');
  refuse(batch, "a gate key over 64 bytes");
  batch            = sample_batch();
  batch.spec_path_ = "/etc/passwd";
  refuse(batch, "an absolute path");
  batch            = sample_batch();
  batch.spec_path_ = "docs/../../x";
  refuse(batch, "a path with ..");
  batch       = sample_batch();
  batch.blob_ = "ABC";
  refuse(batch, "a blob that is not an object id");
  batch = sample_batch();
  for (auto& item : batch.comments_) {
    item.kind_        = "replace";
    item.text_        = std::string(store::max_comment_text_bytes, 't');
    item.replacement_ = std::string(store::max_replacement_bytes, 'r');
    item.quote_       = std::string(store::max_quote_bytes, 'q');
  }
  batch.comments_.resize(3);
  for (auto index = 3; index < 12; ++index) {
    auto more = store::spec_comment{batch.comments_[0]};
    batch.comments_.push_back(std::move(more));
  }
  for (auto index = 0uz; index < batch.comments_.size(); ++index) {
    batch.comments_[index].id_ = std::format("c{}", index);
  }
  refuse(batch, "a batch over 60 KiB");
  CHECK(store::validate(with_id(batch)).error().message().contains("more than 61440 bytes"));
}

TEST_CASE("a batch at its bounds is accepted", "[store][spec][batch]") {
  directory const dir;
  auto            db    = opened(dir);
  auto            batch = sample_batch();
  batch.comments_.resize(1);
  batch.comments_[0].text_           = std::string(store::max_comment_text_bytes, 't');
  batch.comments_[0].replacement_    = std::string(store::max_replacement_bytes, 'r');
  batch.comments_[0].quote_          = std::string(store::max_quote_bytes, 'q');
  batch.comments_[0].requirement_id_ = std::string(64, 'R');
  batch.comments_[0].id_             = std::string(32, 'c');
  batch.by_claimed_                  = std::string(128, 'b');
  batch.gate_run_id_                 = std::string(128, 'k');
  batch.gate_key_                    = "phase-999999.gate-999999";
  REQUIRE(put_batch(db, std::string(128, 'r'), std::string(128, 'k'), with_id(batch)).has_value());

  auto full = sample_batch();
  full.comments_.assign(64, store::spec_comment{full.comments_[2]});
  for (auto index = 0uz; index < full.comments_.size(); ++index) {
    full.comments_[index].id_ = std::format("c{}", index);
  }
  auto put = put_batch(db, "root", "conductor-1", with_id(full));
  INFO((put ? "" : std::string{put.error().message()}));
  REQUIRE(put.has_value());
  CHECK(scalar(db, "select count(*) from spec_comments where batch_id = '" + with_id(full).batch_id_ + "'") == 64);
}

TEST_CASE("a root run holds at most 64 batches, orphans included", "[store][spec][batch]") {
  directory const dir;
  auto            db = opened(dir);
  for (auto index = 0; index < 64; ++index) {
    auto put = put_batch(db, "root", "conductor-1", sample_batch(std::format("{}", index)));
    REQUIRE(put.has_value());
    CHECK(put->created_);
  }
  auto refused = put_batch(db, "root", "conductor-1", sample_batch("64"));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == store::error_code::too_many_batches);
  CHECK(scalar(db, "select count(*) from spec_batches where run_id = 'root'") == 64);
  CHECK(scalar(db, "select count(*) from spec_comments where run_id = 'root'") == 192);

  // A batch already stored is still a no-op at the cap, another root has its own count, and so has a batch of another
  // conductor (the cap is by root).
  auto repeat = put_batch(db, "root", "conductor-1", sample_batch("0"));
  REQUIRE(repeat.has_value());
  CHECK_FALSE(repeat->created_);
  CHECK(put_batch(db, "other", "conductor-1", sample_batch("64")).has_value());
  auto another = put_batch(db, "root", "conductor-2", sample_batch("65", 'a', "conductor-2"));
  REQUIRE_FALSE(another.has_value());
  CHECK(another.error().code() == store::error_code::too_many_batches);
}

TEST_CASE("a batch is read only for its own conductor and root", "[store][spec][batch]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch();
  REQUIRE(put_batch(db, "root", "conductor-1", batch).has_value());

  auto other_conductor = store::get_spec_batch(db, "root", "conductor-2", batch.batch_id_);
  REQUIRE(other_conductor.has_value());
  CHECK_FALSE(other_conductor->has_value());
  auto other_root = store::get_spec_batch(db, "root-2", "conductor-1", batch.batch_id_);
  REQUIRE(other_root.has_value());
  CHECK_FALSE(other_root->has_value());
  auto unknown = store::get_spec_batch(db, "root", "conductor-1", std::string(64, '0'));
  REQUIRE(unknown.has_value());
  CHECK_FALSE(unknown->has_value());
}

TEST_CASE("a stored batch whose rows no longer match its canonical form is reported, not returned", "[store][spec][batch]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch();
  REQUIRE(put_batch(db, "root", "conductor-1", batch).has_value());
  run(db, "update spec_comments set text = 'edited behind the store''s back' where comment_id = 'c3'");
  auto read = store::get_spec_batch(db, "root", "conductor-1", batch.batch_id_);
  REQUIRE_FALSE(read.has_value());
  CHECK(read.error().code() == store::error_code::storage);
  auto history = store::spec_history(db, "root");
  REQUIRE_FALSE(history.has_value());
  CHECK(history.error().code() == store::error_code::storage);
}

TEST_CASE("a spec version is recorded and read back", "[store][spec][version]") {
  directory const dir;
  auto            db = opened(dir);
  auto const      v1 = sample_version();

  auto put = store::put_spec_version(db, "root", "conductor-1", 1, v1, std::nullopt);
  REQUIRE(put.has_value());
  CHECK(put->created_);

  auto read = store::get_spec_version(db, "root", "conductor-1", 1);
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  auto const& stored = **read;
  CHECK(stored.run_id_ == "root");
  CHECK(stored.conductor_run_id_ == "conductor-1");
  CHECK(stored.revision_ == 1);
  CHECK(stored.content_.path_ == "docs/spec.md");
  CHECK(stored.content_.blob_ == blob_of('a'));
  CHECK(stored.content_.bytes_ == static_cast<std::int64_t>(spec_text.size()));
  CHECK(stored.content_.line_count_ == 4);
  CHECK(stored.content_.text_ == spec_text);
  CHECK_FALSE(stored.batch_id_.has_value());
  CHECK(stored.answers_.empty());
  CHECK(stored.recorded_at_ms_ > 0);
}

TEST_CASE("the latest version is read unless a revision is named", "[store][spec][version]") {
  directory const dir;
  auto            db = opened(dir);
  REQUIRE(store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt).has_value());
  REQUIRE(store::put_spec_version(db, "root", "c", 2, sample_version("# Spec 2\n", 'b'), std::nullopt).has_value());
  REQUIRE(store::put_spec_version(db, "other", "c", 1, sample_version(), std::nullopt).has_value());

  auto latest = store::get_spec_version(db, "root", "c", std::nullopt);
  REQUIRE(latest.has_value());
  REQUIRE(latest->has_value());
  CHECK((*latest)->revision_ == 2);
  CHECK((*latest)->content_.text_ == "# Spec 2\n");
  auto first = store::get_spec_version(db, "root", "c", 1);
  REQUIRE(first.has_value());
  REQUIRE(first->has_value());
  CHECK((*first)->content_.blob_ == blob_of('a'));
  auto none = store::get_spec_version(db, "root", "c", 3);
  REQUIRE(none.has_value());
  CHECK_FALSE(none->has_value());
  auto nobody = store::get_spec_version(db, "nobody", std::nullopt, std::nullopt);
  REQUIRE(nobody.has_value());
  CHECK_FALSE(nobody->has_value());

  // A conductor left out resolves to the only one.
  auto only = store::get_spec_version(db, "other", std::nullopt, std::nullopt);
  REQUIRE(only.has_value());
  REQUIRE(only->has_value());
  CHECK((*only)->conductor_run_id_ == "c");
}

TEST_CASE("an identical version repeated is a no-op, other content under its key is a conflict", "[store][spec][version]") {
  directory const dir;
  auto            db = opened(dir);
  REQUIRE(store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt).has_value());
  auto const recorded = scalar(db, "select recorded_at_ms from spec_versions");
  std::this_thread::sleep_for(std::chrono::milliseconds{15});

  auto again = store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt);
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  CHECK(scalar(db, "select count(*) from spec_versions") == 1);
  CHECK(scalar(db, "select recorded_at_ms from spec_versions") == recorded);

  auto changed = store::put_spec_version(db, "root", "c", 1, sample_version("# Spec\nchanged\n", 'b'), std::nullopt);
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().code() == store::error_code::record_conflict);
  auto other_path_version  = sample_version();
  other_path_version.path_ = "docs/other.md";
  auto moved               = store::put_spec_version(db, "root", "c", 1, other_path_version, std::nullopt);
  REQUIRE_FALSE(moved.has_value());
  CHECK(moved.error().code() == store::error_code::record_conflict);
  CHECK(scalar(db, "select count(*) from spec_versions where blob = '" + blob_of('a') + "'") == 1);
  CHECK(scalar(db, "select count(*) from spec_versions") == 1);
}

TEST_CASE("a version outside the bounds writes nothing", "[store][spec][version]") {
  directory const dir;
  auto            db     = opened(dir);
  auto const      refuse = [&](std::int64_t revision, store::spec_version_record const& candidate, std::string_view why) {
    INFO(why);
    auto put = store::put_spec_version(db, "root", "c", revision, candidate, std::nullopt);
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code() == store::error_code::invalid_input);
    CHECK(scalar(db, "select count(*) from spec_versions") == 0);
  };
  refuse(0, sample_version(), "revision 0");
  auto bad = sample_version();
  bad.bytes_ += 1;
  refuse(1, bad, "bytes that are not the size of the text");
  bad = sample_version();
  bad.line_count_ += 1;
  refuse(1, bad, "lines that are not the lines of the text");
  bad = sample_version(std::string_view{"a\0b\n", 4});
  refuse(1, bad, "a NUL");
  bad = sample_version("\xff\xfe\n");
  refuse(1, bad, "text that is not UTF-8");
  auto const big = std::string(store::max_spec_bytes + 1, 'x');
  bad            = sample_version(big);
  refuse(1, bad, "text over 64 KiB");
  bad       = sample_version();
  bad.blob_ = "xyz";
  refuse(1, bad, "a blob that is not an object id");
  bad       = sample_version();
  bad.path_ = "../escape.md";
  refuse(1, bad, "a path with ..");
  bad       = sample_version();
  bad.path_ = "";
  refuse(1, bad, "no path");
  CHECK(store::put_spec_version(db, "", "c", 1, sample_version(), std::nullopt).error().code() ==
        store::error_code::invalid_input);
  CHECK(store::put_spec_version(db, "r", "", 1, sample_version(), std::nullopt).error().code() ==
        store::error_code::invalid_input);
  CHECK(store::put_spec_version(db, std::string(129, 'r'), "c", 1, sample_version(), std::nullopt).error().code() ==
        store::error_code::invalid_input);

  // The bounds themselves are accepted: 64 KiB exactly, and an empty spec.
  CHECK(store::put_spec_version(db, "root", "c", 1, sample_version(std::string(store::max_spec_bytes, 'x')), std::nullopt)
            .has_value());
  CHECK(store::put_spec_version(db, "root", "c", 2, sample_version(""), std::nullopt).has_value());
}

TEST_CASE("lines are counted as the library counts them", "[store][spec][version]") {
  CHECK(store::count_lines("") == 0);
  CHECK(store::count_lines("a") == 1);
  CHECK(store::count_lines("a\n") == 1);
  CHECK(store::count_lines("a\nb") == 2);
  CHECK(store::count_lines("a\n\nb\n") == 3);
  CHECK(store::count_lines("\n") == 1);
}

TEST_CASE("a version records the answers it gives, one for each comment of its batch, in one transaction",
          "[store][spec][answers]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch("1", 'a', "c");
  REQUIRE(store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt).has_value());
  REQUIRE(put_batch(db, "root", "c", batch).has_value());

  auto const v2                 = sample_version("# Spec\nbetter two\nbetter three\n", 'b');
  auto       answered           = answers_for(batch);
  answered.answers_[1].verdict_ = "declined";
  answered.answers_[2].verdict_ = "answered";
  std::ranges::reverse(answered.answers_);

  auto put = store::put_spec_version(db, "root", "c", 2, v2, answered);
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(scalar(db, "select count(*) from spec_answers") == 3);

  auto read = store::get_spec_version(db, "root", "c", 2);
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  CHECK((*read)->batch_id_ == std::optional<std::string>{batch.batch_id_});
  REQUIRE((*read)->answers_.size() == 3);
  // In the batch's comment order, whatever the order they were given in.
  CHECK((*read)->answers_[0].comment_id_ == "c1");
  CHECK((*read)->answers_[0].verdict_ == "applied");
  CHECK((*read)->answers_[0].text_ == "Done for c1.");
  CHECK((*read)->answers_[1].verdict_ == "declined");
  CHECK((*read)->answers_[2].verdict_ == "answered");

  SECTION("the same call again is a no-op, in any order of the answers") {
    auto again = store::put_spec_version(db, "root", "c", 2, v2, answered);
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    std::ranges::reverse(answered.answers_);
    auto reordered = store::put_spec_version(db, "root", "c", 2, v2, answered);
    REQUIRE(reordered.has_value());
    CHECK_FALSE(reordered->created_);
    CHECK(scalar(db, "select count(*) from spec_answers") == 3);
    CHECK(scalar(db, "select count(*) from spec_versions") == 2);
  }
  SECTION("another answer text under the same key is a conflict and changes nothing") {
    answered.answers_[0].text_ = "Done, differently.";
    auto changed               = store::put_spec_version(db, "root", "c", 2, v2, answered);
    REQUIRE_FALSE(changed.has_value());
    CHECK(changed.error().code() == store::error_code::record_conflict);
    CHECK(scalar(db, "select count(*) from spec_answers where text like '%differently%'") == 0);
  }
  SECTION("the same version without its answers is a conflict") {
    auto without = store::put_spec_version(db, "root", "c", 2, v2, std::nullopt);
    REQUIRE_FALSE(without.has_value());
    CHECK(without.error().code() == store::error_code::record_conflict);
  }
  SECTION("a batch another revision has answered cannot be answered again") {
    auto third = store::put_spec_version(db, "root", "c", 3, sample_version("# Spec\nthird\n", 'c'), answered);
    REQUIRE_FALSE(third.has_value());
    CHECK(third.error().code() == store::error_code::record_conflict);
    CHECK(scalar(db, "select count(*) from spec_versions") == 2);
    CHECK(scalar(db, "select count(*) from spec_answers") == 3);
  }
}

TEST_CASE("answers that do not fit the batch are refused and nothing is written", "[store][spec][answers]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch("1", 'a', "c");
  REQUIRE(store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt).has_value());
  REQUIRE(put_batch(db, "root", "c", batch).has_value());
  auto const v2 = sample_version("# Spec\nv2\n", 'b');

  auto const refuse = [&](store::spec_answered const& answered, std::string_view why) {
    INFO(why);
    auto put = store::put_spec_version(db, "root", "c", 2, v2, answered);
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code() == store::error_code::invalid_input);
    CHECK(scalar(db, "select count(*) from spec_versions") == 1);
    CHECK(scalar(db, "select count(*) from spec_answers") == 0);
  };
  auto answered = answers_for(batch);
  answered.answers_.pop_back();
  refuse(answered, "a missing answer");
  answered = answers_for(batch);
  answered.answers_.push_back({.comment_id_ = "c9", .verdict_ = "applied", .text_ = "No such comment."});
  refuse(answered, "an answer to a comment the batch does not have");
  answered                         = answers_for(batch);
  answered.answers_[2].comment_id_ = "c1";
  refuse(answered, "a repeated answer");
  answered                      = answers_for(batch);
  answered.answers_[0].verdict_ = "maybe";
  refuse(answered, "a verdict");
  answered                   = answers_for(batch);
  answered.answers_[0].text_ = "";
  refuse(answered, "an empty answer");
  answered                   = answers_for(batch);
  answered.answers_[0].text_ = std::string(store::max_answer_bytes + 1, 'a');
  refuse(answered, "an answer over 1,024 bytes");
  answered                   = answers_for(batch);
  answered.answers_[0].text_ = "  \n ";
  refuse(answered, "a blank answer");
  answered                   = answers_for(batch);
  answered.answers_[0].text_ = "bell\a";
  refuse(answered, "a control character");
  answered.answers_.clear();
  refuse(answered, "no answers");
  answered           = answers_for(batch);
  answered.batch_id_ = std::string(64, '0');
  refuse(answered, "a batch that is not stored");
  answered           = answers_for(batch);
  answered.batch_id_ = "short";
  refuse(answered, "a batch id that is not a digest");

  // A batch of another conductor is not this conductor's to answer, though it is stored under the same root.
  auto const foreign = sample_batch("2", 'a', "c-other");
  REQUIRE(put_batch(db, "root", "c-other", foreign).has_value());
  refuse(answers_for(foreign), "a batch of another conductor");

  // The bound itself is accepted.
  auto bounded              = answers_for(batch);
  bounded.answers_[0].text_ = std::string(store::max_answer_bytes, 'a');
  CHECK(store::put_spec_version(db, "root", "c", 2, v2, bounded).has_value());
}

TEST_CASE("two conductors under one root do not collide", "[store][spec][conductors]") {
  directory const dir;
  auto            db     = opened(dir);
  auto const      first  = sample_batch("1", 'a', "conductor-a");
  auto const      second = sample_batch("1", 'a', "conductor-b");
  REQUIRE(store::put_spec_version(db, "root", "conductor-a", 1, sample_version(), std::nullopt).has_value());
  REQUIRE(store::put_spec_version(db, "root", "conductor-b", 1, sample_version("# Other spec\n", 'b'), std::nullopt).has_value());
  REQUIRE(put_batch(db, "root", "conductor-a", first).has_value());
  REQUIRE(put_batch(db, "root", "conductor-b", second).has_value());
  REQUIRE(store::put_spec_version(db, "root", "conductor-a", 2, sample_version("# Spec\nv2a\n", 'c'), answers_for(first))
              .has_value());

  SECTION("a conductor left out is ambiguous and the message lists both") {
    auto read = store::get_spec_version(db, "root", std::nullopt, std::nullopt);
    REQUIRE_FALSE(read.has_value());
    CHECK(read.error().code() == store::error_code::ambiguous_conductor);
    CHECK(read.error().message().contains("conductor-a"));
    CHECK(read.error().message().contains("conductor-b"));
  }
  SECTION("each conductor reads its own versions") {
    auto a = store::get_spec_version(db, "root", "conductor-a", std::nullopt);
    auto b = store::get_spec_version(db, "root", "conductor-b", std::nullopt);
    REQUIRE((a.has_value() && a->has_value() && b.has_value() && b->has_value()));
    CHECK((*a)->revision_ == 2);
    CHECK((*b)->revision_ == 1);
    CHECK((*b)->content_.text_ == "# Other spec\n");
  }
  SECTION("a conductor does not read, or answer, the batch of another") {
    auto read = store::get_spec_batch(db, "root", "conductor-b", first.batch_id_);
    REQUIRE(read.has_value());
    CHECK_FALSE(read->has_value());
    auto foreign = store::put_spec_version(db, "root", "conductor-b", 2, sample_version("# B2\n", 'd'), answers_for(first));
    REQUIRE_FALSE(foreign.has_value());
    CHECK(foreign.error().code() == store::error_code::invalid_input);
  }
  SECTION("the history groups by conductor") {
    auto history = store::spec_history(db, "root");
    REQUIRE(history.has_value());
    REQUIRE(history->conductors_.size() == 2);
    CHECK(history->conductors_[0].conductor_run_id_ == "conductor-a");
    CHECK(history->conductors_[0].versions_.size() == 2);
    CHECK(history->conductors_[0].batches_.size() == 1);
    CHECK(history->conductors_[1].conductor_run_id_ == "conductor-b");
    CHECK(history->conductors_[1].versions_.size() == 1);
    CHECK(history->conductors_[1].batches_.size() == 1);
  }
}

TEST_CASE("the history lists versions by revision, batches by send, with the answers", "[store][spec][history]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      first = sample_batch("1", 'a', "c");
  REQUIRE(store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt).has_value());
  REQUIRE(put_batch(db, "root", "c", first).has_value());
  std::this_thread::sleep_for(std::chrono::milliseconds{5});
  auto const second = sample_batch("2", 'b', "c");
  REQUIRE(put_batch(db, "root", "c", second).has_value());
  REQUIRE(store::put_spec_version(db, "root", "c", 2, sample_version("# Spec\nv2\n", 'b'), answers_for(first)).has_value());
  REQUIRE(put_batch(db, "elsewhere", "c", sample_batch("3", 'a', "c")).has_value());

  auto history = store::spec_history(db, "root");
  REQUIRE(history.has_value());
  CHECK(history->run_id_ == "root");
  REQUIRE(history->conductors_.size() == 1);
  auto const& entry = history->conductors_[0];
  REQUIRE(entry.versions_.size() == 2);
  CHECK(entry.versions_[0].revision_ == 1);
  CHECK(entry.versions_[1].revision_ == 2);
  CHECK(entry.versions_[1].answers_.size() == 3);
  REQUIRE(entry.batches_.size() == 2);
  CHECK(entry.batches_[0].content_.batch_id_ == first.batch_id_);
  CHECK(entry.batches_[1].content_.batch_id_ == second.batch_id_);
  CHECK(entry.batches_[0].content_.comments_.size() == 3);

  auto empty = store::spec_history(db, "nobody");
  REQUIRE(empty.has_value());
  CHECK(empty->conductors_.empty());
}

TEST_CASE("rows may precede and outlive their run: nothing joins the engine's file", "[store][spec][rules]") {
  directory const dir;
  auto            db = opened(dir);
  // A batch is recorded before any version of its run exists, and a version before the batch that it answers.
  auto const batch = sample_batch("1", 'a', "c");
  REQUIRE(put_batch(db, "run-that-is-not-in-any-engine-file", "c", batch).has_value());
  CHECK(scalar(db, "select count(*) from pragma_database_list where name not in ('main', 'temp')") == 0);
  CHECK(scalar(db, "select count(distinct id) from pragma_foreign_key_list('spec_comments')") == 1);
  CHECK(scalar(db, "select count(distinct id) from pragma_foreign_key_list('spec_answers')") == 2);
  CHECK(scalar(db, "select count(*) from pragma_foreign_key_list('spec_versions')") == 0);
  // A batch names its gate, a row of Centurion's own `gates` table, by one composite key: the only key that leaves the spec
  // tables.
  CHECK(scalar(db, "select count(distinct id) from pragma_foreign_key_list('spec_batches')") == 1);
  CHECK(scalar(db, "select count(*) from pragma_foreign_key_list('spec_batches') where \"table\" <> 'gates'") == 0);
  CHECK(scalar(db,
               "select count(*) from pragma_foreign_key_list('spec_answers') where \"table\" not like 'spec\\_%' escape '\\'") ==
        0);
  CHECK(scalar(db, "select count(*) from pragma_foreign_key_list('spec_comments') where \"table\" <> 'spec_batches'") == 0);
}

TEST_CASE("the foreign keys and checks of the spec tables hold inside the file", "[store][spec][rules]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch("1", 'a', "c");
  REQUIRE(store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt).has_value());
  REQUIRE(put_batch(db, "root", "c", batch).has_value());
  REQUIRE(store::put_spec_version(db, "root", "c", 2, sample_version("# Spec\nv2\n", 'b'), answers_for(batch)).has_value());
  auto const fails = [&](std::string_view sql) {
    return !sqlite::execute_sql(db.native_handle(), sql, "constraint").has_value();
  };

  CHECK(fails("insert into spec_comments values ('root', 'no-such-batch', 1, 'c1', 'remark', 1, 1, '', null, 't', null)"));
  CHECK(fails("insert into spec_answers values ('root', 'c', 2, '" + batch.batch_id_ + "', 'no-such-comment', 'applied', 't')"));
  CHECK(fails("insert into spec_answers values ('root', 'c', 9, '" + batch.batch_id_ + "', 'c1', 'applied', 't')"));
  CHECK(fails("update spec_answers set verdict = 'maybe'"));
  CHECK(fails("update spec_answers set text = ''"));
  CHECK(fails("update spec_comments set kind = 'edit'"));
  CHECK(fails("update spec_comments set replacement = null where comment_id = 'c1'"));
  CHECK(fails("update spec_comments set replacement = 'x' where comment_id = 'c3'"));
  CHECK(fails("update spec_comments set line_end = 0 where comment_id = 'c1'"));
  CHECK(fails("update spec_batches set actor_kind = 'robot'"));
  CHECK(fails("update spec_versions set revision = 0 where revision = 1"));
  CHECK(fails("update spec_versions set bytes = bytes + 1 where revision = 1"));
  // A batch that has been answered cannot be deleted from under its answers; one that has not can, with its comments.
  CHECK(fails("delete from spec_batches"));
  auto const unanswered = sample_batch("2", 'a', "c");
  REQUIRE(put_batch(db, "root", "c", unanswered).has_value());
  run(db, "delete from spec_batches where batch_id = '" + unanswered.batch_id_ + "'");
  CHECK(scalar(db, "select count(*) from spec_comments") == 3);
}

TEST_CASE("the store's sources and migrations name no engine table, no ATTACH and no engine migrator", "[store][rules]") {
  auto const here       = fs::path{std::source_location::current().file_name()};
  auto const store_dir  = here.parent_path();
  auto const migrations = store_dir.parent_path().parent_path() / "migrations";
  REQUIRE(fs::is_directory(store_dir));
  REQUIRE(fs::is_directory(migrations));

  // The tables of the engine's database (its migrations 0001 to 0012), and the calls that would reach them.
  static constexpr std::array engine_tables{"activities",
                                            "activity_attempt_resource_reservations",
                                            "activity_attempts",
                                            "activity_contracts",
                                            "activity_effect_records",
                                            "activity_lua_modules",
                                            "activity_lua_sources",
                                            "activity_park_deadlines",
                                            "bundle_run_admissions",
                                            "capability_calls",
                                            "durable_timers",
                                            "engine_requests",
                                            "interactions",
                                            "lua_module_sources",
                                            "run_capability_grants",
                                            "run_control_outcomes",
                                            "run_effect_settings",
                                            "run_owners",
                                            "run_resource_budgets",
                                            "workflow_bundle_grants",
                                            "workflow_bundle_lifecycle",
                                            "workflow_bundles",
                                            "workflow_child_groups",
                                            "workflow_child_items",
                                            "workflow_definition_modules",
                                            "workflow_definitions",
                                            "workflow_events",
                                            "workflow_runs",
                                            "workflow_signal_waits",
                                            "workflow_signals",
                                            "_sqlx_migrations"};
  auto                        inspected = 0;
  for (auto const& directory : {store_dir, migrations}) {
    for (auto const& entry : fs::directory_iterator{directory}) {
      auto const name = entry.path().filename().string();
      if (!entry.is_regular_file() || name.ends_with(".t.cpp") || name == "CMakeLists.txt" || name.ends_with(".md")) {
        continue;
      }
      ++inspected;
      INFO(name);
      auto const text  = file_bytes(entry.path());
      auto const words = words_of(text);
      CHECK_FALSE(words.contains("attach"));
      CHECK_FALSE(words.contains("detach"));
      CHECK_FALSE(words.contains("engine::migrate"));
      CHECK_FALSE(words.contains("migrate::run"));
      for (auto const* table : engine_tables) {
        INFO(table);
        CHECK_FALSE(words.contains(table));
      }
    }
  }
  CHECK(inspected >= 5);
}

// ---------------------------------------------------------------------------
// Actors and action grants

namespace {

auto grants_of(store::actor const& value) -> std::vector<std::string> {
  return value.grants_;
}

auto every_action() -> std::vector<std::string> {
  return {store::actions.begin(), store::actions.end()};
}

} // namespace

TEST_CASE("migration 0009 creates owner for local with every grant and the conductor with none, once", "[store][actors]") {
  directory const dir;
  {
    auto db = store::open_writer(dir.path(), identity);
    REQUIRE(db.has_value());
    REQUIRE(store::migrate(*db).has_value());
  }
  auto db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(scalar(*db, "select count(*) from actors") == 2);

  auto owner = store::actor_for_principal(*db, "local");
  REQUIRE(owner.has_value());
  REQUIRE(owner->has_value());
  CHECK((*owner)->name_ == "owner");
  CHECK((*owner)->kind_ == store::actor_kind::person);
  CHECK((*owner)->actor_id_.size() == 36);
  CHECK(grants_of(**owner) == every_action());
  // The owner's first grants are recorded as its own.
  CHECK(scalar(*db, "select count(*) from action_grants where granted_by_actor_id = actor_id") == 8);

  auto conductor = store::actor_for_bundle(*db, "centurion-delivery-conductor");
  REQUIRE(conductor.has_value());
  REQUIRE(conductor->has_value());
  CHECK((*conductor)->kind_ == store::actor_kind::workflow);
  CHECK((*conductor)->name_ == "centurion-delivery-conductor");
  CHECK((*conductor)->grants_.empty());
  CHECK_FALSE((*conductor)->principal_.has_value());

  auto listed = store::list_actors(*db);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 2);
  CHECK(listed->front().name_ == "owner");
  CHECK(listed->back().name_ == "centurion-delivery-conductor");
}

TEST_CASE("the actor tables hold their rules in the schema", "[store][actors]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const     fails = [&](std::string_view sql) { return !sqlite::execute_sql(db->native_handle(), sql, "test").has_value(); };
  constexpr auto id    = std::string_view{"00000000-0000-4000-8000-000000000001"};
  // A person needs a principal and no bundle; a workflow a bundle and no principal.
  CHECK(fails(std::format("insert into actors values ('{}', 'person', 'p', null, null, 1)", id)));
  CHECK(fails(std::format("insert into actors values ('{}', 'person', 'p', 'p', 'b', 1)", id)));
  CHECK(fails(std::format("insert into actors values ('{}', 'workflow', 'w', 'p', null, 1)", id)));
  CHECK(fails(std::format("insert into actors values ('{}', 'robot', 'r', 'r', null, 1)", id)));
  CHECK(fails(std::format("insert into actors values ('{}', 'person', 'Bad Name', 'x', null, 1)", id)));
  // One actor per principal, per bundle, and per name of a kind.
  CHECK(fails(std::format("insert into actors values ('{}', 'person', 'other', 'local', null, 1)", id)));
  CHECK(fails(std::format("insert into actors values ('{}', 'person', 'owner', 'x', null, 1)", id)));
  CHECK(fails(std::format("insert into actors values ('{}', 'workflow', 'w', null, 'centurion-delivery-conductor', 1)", id)));
  // A grant names a known action of a known actor.
  CHECK(fails(std::format("insert into action_grants values ('{}', 'comment', 1, '{}')", id, id)));
  CHECK(fails("update action_grants set action = 'fly'"));
  // Removing an actor removes its grants.
  run(*db, "delete from actors where name = 'owner'");
  CHECK(scalar(*db, "select count(*) from action_grants") == 0);
}

TEST_CASE("an actor is added once, and its name, principal and bundle are its own", "[store][actors]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto alice = store::add_actor(*db, store::actor_kind::person, "alice", "alice");
  REQUIRE(alice.has_value());
  CHECK(alice->second);
  CHECK(alice->first.grants_.empty());
  CHECK(alice->first.principal_ == std::optional<std::string>{"alice"});

  SECTION("adding the same actor again changes nothing") {
    auto again = store::add_actor(*db, store::actor_kind::person, "alice", "alice");
    REQUIRE(again.has_value());
    CHECK_FALSE(again->second);
    CHECK(again->first.actor_id_ == alice->first.actor_id_);
  }
  SECTION("a name or a principal that belongs to another actor is a conflict") {
    auto taken = store::add_actor(*db, store::actor_kind::person, "alice", "other");
    REQUIRE_FALSE(taken.has_value());
    CHECK(taken.error().code() == store::error_code::record_conflict);
    auto mapped = store::add_actor(*db, store::actor_kind::person, "bob", "alice");
    REQUIRE_FALSE(mapped.has_value());
    CHECK(mapped.error().code() == store::error_code::record_conflict);
  }
  SECTION("a workflow may share a person's name") {
    auto reviewer = store::add_actor(*db, store::actor_kind::workflow, "alice", "alice-reviewer");
    REQUIRE(reviewer.has_value());
    CHECK(reviewer->first.bundle_ == std::optional<std::string>{"alice-reviewer"});
  }
  SECTION("bad names and principals are refused") {
    for (auto const name : {"", "Alice", "a b", "x/y"}) {
      auto refused = store::add_actor(*db, store::actor_kind::person, name, "p");
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code() == store::error_code::invalid_input);
    }
    auto principal = store::add_actor(*db, store::actor_kind::person, "carol", "Not A Scope");
    REQUIRE_FALSE(principal.has_value());
    CHECK(principal.error().code() == store::error_code::invalid_input);
  }
}

TEST_CASE("authorizing a person checks its mapping, then its grant", "[store][actors]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto owner = store::actor_for_principal(*db, "local");
  REQUIRE(owner.has_value());
  REQUIRE(owner->has_value());
  auto alice = store::add_actor(*db, store::actor_kind::person, "alice", "alice");
  REQUIRE(alice.has_value());
  auto const comment = std::vector<std::string>{"comment", "ready"};
  auto       granted = store::grant_actions(*db, alice->first.actor_id_, comment, (*owner)->actor_id_);
  REQUIRE(granted.has_value());
  CHECK(*granted == comment);

  CHECK(store::authorize_person(*db, "alice", "comment").has_value());
  CHECK(store::authorize_person(*db, "alice", "ready").has_value());
  auto begin = store::authorize_person(*db, "alice", "begin");
  REQUIRE_FALSE(begin.has_value());
  CHECK(begin.error().code() == store::error_code::not_granted);
  auto stranger = store::authorize_person(*db, "stranger", "comment");
  REQUIRE_FALSE(stranger.has_value());
  CHECK(stranger.error().code() == store::error_code::actor_not_found);
  // A workflow's bundle name is no principal.
  auto bundle = store::authorize_person(*db, "centurion-delivery-conductor", "comment");
  REQUIRE_FALSE(bundle.has_value());
  CHECK(bundle.error().code() == store::error_code::actor_not_found);
  auto unknown = store::authorize_person(*db, "alice", "fly");
  REQUIRE_FALSE(unknown.has_value());
  CHECK(unknown.error().code() == store::error_code::invalid_input);
}

TEST_CASE("grants and revokes report what they changed, and the last manager keeps manage", "[store][actors]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto owner = store::actor_for_principal(*db, "local");
  REQUIRE(owner.has_value());
  REQUIRE(owner->has_value());
  auto const owner_id = (*owner)->actor_id_;
  auto       alice    = store::add_actor(*db, store::actor_kind::person, "alice", "alice");
  REQUIRE(alice.has_value());
  auto const alice_id = alice->first.actor_id_;

  auto const steer_comment = std::vector<std::string>{"steer", "comment"};
  auto       first         = store::grant_actions(*db, alice_id, steer_comment, owner_id);
  REQUIRE(first.has_value());
  CHECK(*first == std::vector<std::string>{"comment", "steer"});
  auto again = store::grant_actions(*db, alice_id, steer_comment, owner_id);
  REQUIRE(again.has_value());
  CHECK(again->empty());
  CHECK(scalar(*db, "select count(*) from action_grants where granted_by_actor_id <> actor_id") == 2);

  auto const steer   = std::vector<std::string>{"steer", "begin"};
  auto       revoked = store::revoke_actions(*db, alice_id, steer);
  REQUIRE(revoked.has_value());
  CHECK(*revoked == std::vector<std::string>{"steer"});
  auto now = store::find_actor(*db, store::actor_kind::person, "alice");
  REQUIRE(now.has_value());
  REQUIRE(now->has_value());
  CHECK(grants_of(**now) == std::vector<std::string>{"comment"});

  SECTION("unknown actions, no actions and unknown actors are refused") {
    auto const fly = std::vector<std::string>{"fly"};
    CHECK(store::grant_actions(*db, alice_id, fly, owner_id).error().code() == store::error_code::invalid_input);
    CHECK(store::grant_actions(*db, alice_id, {}, owner_id).error().code() == store::error_code::invalid_input);
    auto const comment = std::vector<std::string>{"comment"};
    CHECK(store::grant_actions(*db, "no-such-actor", comment, owner_id).error().code() == store::error_code::actor_not_found);
    CHECK(store::revoke_actions(*db, "no-such-actor", comment).error().code() == store::error_code::actor_not_found);
  }
  SECTION("the last person holding manage keeps it, until another person holds it") {
    auto const manage = std::vector<std::string>{"manage"};
    auto       last   = store::revoke_actions(*db, owner_id, manage);
    REQUIRE_FALSE(last.has_value());
    CHECK(last.error().code() == store::error_code::invalid_input);
    REQUIRE(store::grant_actions(*db, alice_id, manage, owner_id).has_value());
    auto handed = store::revoke_actions(*db, owner_id, manage);
    REQUIRE(handed.has_value());
    CHECK(*handed == manage);
  }
}

TEST_CASE("a store that predates the actor tables lists no actors", "[store][actors]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    std::erase_if(scripts, [](auto const& script) {
      return script.first.starts_with("0009") || script.first.starts_with("0010") || script.first.starts_with("0011") ||
             script.first.starts_with("0012") || script.first.starts_with("0013") || script.first.starts_with("0014") ||
             script.first.starts_with("0015") || script.first.starts_with("0016") || script.first.starts_with("0017") ||
             script.first.starts_with("0018") || script.first.starts_with("0019") || script.first.starts_with("0020") ||
             script.first.starts_with("0021");
    });
    auto set = migrator_for(scripts);
    auto db  = raw_open(dir.path());
    REQUIRE(set.run(db).has_value());
  }
  auto opened = store::open_reader(dir.path(), identity);
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto listed = store::list_actors((*opened)->connection_);
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
  auto local = store::actor_for_principal((*opened)->connection_, "local");
  REQUIRE(local.has_value());
  CHECK_FALSE(local->has_value());
}

namespace {

auto owner_attempt(store::database& db, std::string_view action, std::string_view key) -> store::action_attempt {
  auto owner = store::actor_for_principal(db, "local");
  REQUIRE(owner.has_value());
  REQUIRE(owner->has_value());
  return store::action_attempt{
      .actor_id_ = (**owner).actor_id_, .action_ = std::string{action}, .principal_ = "local", .request_key_ = std::string{key}};
}

auto revise_attempt(store::spec_batch const& /*batch*/, std::string_view answer_id = "answer-1") -> store::gate_answer {
  return store::gate_answer{.answer_id_      = std::string{answer_id},
                            .interaction_id_ = "i-1",
                            .decision_       = "revise",
                            .reason_         = {},
                            .by_principal_   = "local"};
}

} // namespace

TEST_CASE("a send writes the batch, its revise attempt and its action record in one transaction", "[store][spec][actions]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      batch = sample_batch("1", 'a', "c");
  REQUIRE(
      store::put_gate(db, "root", "c", batch.gate_key_,
                      store::gate{.name_ = "spec", .summary_ = "Review the spec", .answers_ = {"approve", "reject", "revise"}})
          .has_value());
  auto const acted = owner_attempt(db, "comment", "s-1");

  auto sent = store::put_spec_send(db, "root", "c", batch, revise_attempt(batch), acted);
  REQUIRE(sent.has_value());
  CHECK(sent->created_);
  CHECK(scalar(db, "select count(*) from spec_batches") == 1);
  CHECK(scalar(db, "select count(*) from gate_answers where decision = 'revise'") == 1);
  auto record = store::get_action_record(db, "root", "spec_batch", batch.batch_id_);
  REQUIRE(record.has_value());
  REQUIRE(record->has_value());
  CHECK((*record)->action_ == "comment");
  CHECK((*record)->state_ == store::action_state::pending);

  // The same send again writes nothing.
  auto again = store::put_spec_send(db, "root", "c", batch, revise_attempt(batch), acted);
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  CHECK(scalar(db, "select count(*) from gate_answers") == 1);

  // An attempt under the same id with other content is refused, and the transaction leaves no second batch behind.
  auto other         = sample_batch("1", 'a', "c");
  other.by_claimed_  = "someone";
  other              = with_id(other);
  auto changed       = revise_attempt(other);
  changed.reason_    = "other";
  auto const refused = store::put_spec_send(db, "root", "c", other, changed, acted);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == store::error_code::record_conflict);
  CHECK(scalar(db, "select count(*) from spec_batches") == 1);
  CHECK(scalar(db, "select count(*) from spec_comments") == 3);
}

TEST_CASE("a ready verdict names a recorded version, and counts for it only once delivered", "[store][spec][actions]") {
  directory const dir;
  auto            db = opened(dir);
  REQUIRE(store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt).has_value());
  auto const acted = owner_attempt(db, "ready", "r-1");
  auto const verdict =
      store::spec_ready_verdict{.verdict_id_ = "v-1", .conductor_run_id_ = "c", .revision_ = 1, .blob_ = blob_of('a')};

  auto unknown       = verdict;
  unknown.blob_      = blob_of('b');
  auto const refused = store::put_spec_ready(db, "root", unknown, acted, store::action_state::pending);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == store::error_code::invalid_input);
  CHECK(scalar(db, "select count(*) from spec_ready") == 0);

  auto put = store::put_spec_ready(db, "root", verdict, acted, store::action_state::pending);
  REQUIRE(put.has_value());
  CHECK(put->created_);
  auto pending = store::ready_for_version(db, "root", "c", blob_of('a'));
  REQUIRE(pending.has_value());
  CHECK_FALSE(pending->has_value());

  REQUIRE(store::set_action_state(db, "root", "spec_ready", "v-1", store::action_state::delivered).has_value());
  auto ready = store::ready_for_version(db, "root", "c", blob_of('a'));
  REQUIRE(ready.has_value());
  REQUIRE(ready->has_value());
  CHECK((*ready)->actor_name_ == "owner");
  CHECK((*ready)->actor_kind_ == store::actor_kind::person);
  CHECK((*ready)->content_.revision_ == 1);

  auto again = store::put_spec_ready(db, "root", verdict, acted, store::action_state::pending);
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  auto listed = store::list_spec_ready(db, "root");
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK(listed->front().state_ == std::optional{store::action_state::delivered});

  auto other      = verdict;
  other.revision_ = 2;
  auto conflict   = store::put_spec_ready(db, "root", other, acted, store::action_state::pending);
  REQUIRE_FALSE(conflict.has_value());
}

TEST_CASE("a version written by the loop carries its action record, recorded", "[store][spec][actions]") {
  directory const dir;
  auto            db        = opened(dir);
  auto            conductor = store::actor_for_bundle(db, "centurion-delivery-conductor");
  REQUIRE(conductor.has_value());
  REQUIRE(conductor->has_value());
  auto const acted = store::action_attempt{
      .actor_id_ = (**conductor).actor_id_, .action_ = "revise_loop", .principal_ = std::nullopt, .request_key_ = std::nullopt};
  REQUIRE(store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt, acted).has_value());
  // A retry of the committed write is a no-op that keeps the one record.
  auto again = store::put_spec_version(db, "root", "c", 1, sample_version(), std::nullopt, acted);
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  auto record = store::get_action_record(db, "root", "spec_version", store::spec_version_record_key("c", 1));
  REQUIRE(record.has_value());
  REQUIRE(record->has_value());
  CHECK((*record)->actor_id_ == (**conductor).actor_id_);
  CHECK((*record)->state_ == store::action_state::recorded);
  CHECK(scalar(db, "select count(*) from action_records") == 1);
}

// The Codex calls of a run tree and the tokens they used: a row when a call launches, its tokens when
// it ends, and the sum of a root run's finished calls for the per-run token ceiling.
TEST_CASE("the Codex calls of a root run are recorded and their finished tokens summed", "[store][codex]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const first =
      store::codex_call_key{.run_id_ = "root-1", .caller_run_id_ = "root-1", .activity_id_ = "ask", .attempt_id_ = "a1"};
  auto const second =
      store::codex_call_key{.run_id_ = "root-1", .caller_run_id_ = "child-1", .activity_id_ = "call", .attempt_id_ = "a2"};
  auto const other =
      store::codex_call_key{.run_id_ = "root-2", .caller_run_id_ = "root-2", .activity_id_ = "ask", .attempt_id_ = "a3"};

  CHECK(store::codex_tokens(*db, "root-1") == std::uint64_t{0});
  REQUIRE(store::begin_codex_call(*db, first).has_value());
  REQUIRE(store::begin_codex_call(*db, second).has_value());
  REQUIRE(store::begin_codex_call(*db, other).has_value());
  // Calls still running count nothing: two launched calls see a sum of 0.
  CHECK(store::codex_tokens(*db, "root-1") == std::uint64_t{0});

  REQUIRE(store::finish_codex_call(*db, first, 500, 100).has_value());
  CHECK(store::codex_tokens(*db, "root-1") == std::uint64_t{600});
  REQUIRE(store::finish_codex_call(*db, second, 550, 50).has_value());
  REQUIRE(store::finish_codex_call(*db, other, 7, 3).has_value());
  CHECK(store::codex_tokens(*db, "root-1") == std::uint64_t{1200});
  CHECK(store::codex_tokens(*db, "root-2") == std::uint64_t{10});
  CHECK(store::codex_tokens(*db, "root-3") == std::uint64_t{0});

  SECTION("an attempt launches once and finishes once") {
    CHECK(store::begin_codex_call(*db, first).error().code() == store::error_code::record_conflict);
    CHECK(store::finish_codex_call(*db, first, 1, 1).error().code() == store::error_code::record_conflict);
    auto const never =
        store::codex_call_key{.run_id_ = "root-1", .caller_run_id_ = "root-1", .activity_id_ = "ask", .attempt_id_ = "a9"};
    CHECK(store::finish_codex_call(*db, never, 1, 1).error().code() == store::error_code::invalid_input);
    CHECK(store::codex_tokens(*db, "root-1") == std::uint64_t{1200});
  }
  SECTION("identifiers are bounded") {
    auto const empty = store::codex_call_key{.run_id_ = "", .caller_run_id_ = "r", .activity_id_ = "a", .attempt_id_ = "t"};
    CHECK(store::begin_codex_call(*db, empty).error().code() == store::error_code::invalid_input);
    CHECK(store::codex_tokens(*db, std::string(129, 'r')).error().code() == store::error_code::invalid_input);
  }
  SECTION("the counts survive a reopen") {
    db = store::open_writer(dir.path(), identity);
    REQUIRE(db.has_value());
    CHECK(store::codex_tokens(*db, "root-1") == std::uint64_t{1200});
  }
}

TEST_CASE("a store that predates the Codex call table has recorded no tokens", "[store][codex]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    std::erase_if(scripts, [](auto const& script) {
      return script.first.starts_with("0011") || script.first.starts_with("0012") || script.first.starts_with("0013") ||
             script.first.starts_with("0014") || script.first.starts_with("0015") || script.first.starts_with("0016") ||
             script.first.starts_with("0017") || script.first.starts_with("0018") || script.first.starts_with("0019") ||
             script.first.starts_with("0020") || script.first.starts_with("0021");
    });
    auto set = migrator_for(scripts);
    auto db  = raw_open(dir.path());
    REQUIRE(set.run(db).has_value());
  }
  auto opened = store::open_reader(dir.path(), identity);
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  CHECK(store::codex_tokens((*opened)->connection_, "root-1") == std::uint64_t{0});
}

TEST_CASE("a running turn's progress row is written, updated and removed", "[store][turn]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto row = store::turn_progress_row{.run_id_           = "root-1",
                                      .caller_run_id_    = "run-2",
                                      .activity_id_      = "act-3",
                                      .attempt_id_       = "att-1",
                                      .model_            = "claude-opus-5-5",
                                      .output_tokens_    = 5,
                                      .block_type_       = "thinking",
                                      .started_at_ms_    = 1000,
                                      .last_event_at_ms_ = 1000};
  REQUIRE(store::put_turn_progress(*db, row).has_value());
  row.output_tokens_    = 40;
  row.block_type_       = "text";
  row.started_at_ms_    = 9999;
  row.last_event_at_ms_ = 2000;
  REQUIRE(store::put_turn_progress(*db, row).has_value());
  auto rows = store::turn_progress(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 1);
  CHECK(rows->front().output_tokens_ == 40);
  CHECK(rows->front().block_type_ == "text");
  CHECK(rows->front().started_at_ms_ == 1000);
  CHECK(rows->front().last_event_at_ms_ == 2000);

  row.block_type_ = "server_tool_use";
  CHECK(store::put_turn_progress(*db, row).error().code() == store::error_code::invalid_input);

  auto const key =
      store::turn_progress_key{.run_id_ = "root-1", .caller_run_id_ = "run-2", .activity_id_ = "act-3", .attempt_id_ = "att-1"};
  REQUIRE(store::end_turn_progress(*db, key).has_value());
  REQUIRE(store::end_turn_progress(*db, key).has_value());
  rows = store::turn_progress(*db, "root-1");
  REQUIRE(rows.has_value());
  CHECK(rows->empty());
}

TEST_CASE("a running turn's row carries its vendor, text tail, tool uses and usage, within its bounds", "[store][turn]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto row               = store::turn_progress_row{.run_id_           = "root-1",
                                                    .caller_run_id_    = "run-2",
                                                    .activity_id_      = "act-3",
                                                    .attempt_id_       = "att-1",
                                                    .model_            = "sonnet",
                                                    .output_tokens_    = 9,
                                                    .block_type_       = "",
                                                    .started_at_ms_    = 1000,
                                                    .last_event_at_ms_ = 1000};
  row.vendor_            = "claude";
  row.text_              = "Looking at the file. é";
  row.tools_             = {{.tool_ = "Read", .target_ = "a.txt", .status_ = "ran"},
                            {.tool_ = "Bash", .target_ = std::nullopt, .status_ = "asked"}};
  row.tools_truncated_   = true;
  row.input_tokens_      = 10;
  row.cache_read_tokens_ = 7;
  REQUIRE(store::put_turn_progress(*db, row).has_value());
  auto rows = store::turn_progress(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 1);
  auto const& read = rows->front();
  CHECK(read.vendor_ == "claude");
  CHECK(read.text_ == "Looking at the file. é");
  REQUIRE(read.tools_.size() == 2);
  CHECK(read.tools_[0].tool_ == "Read");
  CHECK(read.tools_[0].target_ == "a.txt");
  CHECK(read.tools_[0].status_ == "ran");
  CHECK_FALSE(read.tools_[1].target_.has_value());
  CHECK(read.tools_truncated_);
  CHECK(read.input_tokens_ == 10);
  CHECK(read.cache_read_tokens_ == 7);
  CHECK_FALSE(read.cache_write_tokens_.has_value());

  auto bad    = row;
  bad.vendor_ = "openai";
  CHECK(store::put_turn_progress(*db, bad).error().code() == store::error_code::invalid_input);
  bad       = row;
  bad.text_ = std::string(store::max_turn_text_bytes + 1, 'x');
  CHECK(store::put_turn_progress(*db, bad).error().code() == store::error_code::invalid_input);
  bad = row;
  bad.tools_ =
      std::vector<store::turn_progress_tool>(store::max_turn_tools + 1, {.tool_ = "Read", .target_ = {}, .status_ = "ran"});
  CHECK(store::put_turn_progress(*db, bad).error().code() == store::error_code::invalid_input);
  bad                   = row;
  bad.tools_[0].status_ = "maybe";
  CHECK(store::put_turn_progress(*db, bad).error().code() == store::error_code::invalid_input);
  bad                   = row;
  bad.tools_[0].target_ = std::string(store::max_turn_target_bytes + 1, 'p');
  CHECK(store::put_turn_progress(*db, bad).error().code() == store::error_code::invalid_input);
}

TEST_CASE("a store from before migration 0013 reads its turns' rows without their content", "[store][turn]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    std::erase_if(scripts, [](auto const& script) {
      return script.first.starts_with("0013") || script.first.starts_with("0014") || script.first.starts_with("0015") ||
             script.first.starts_with("0016") || script.first.starts_with("0017") || script.first.starts_with("0018") ||
             script.first.starts_with("0019") || script.first.starts_with("0020") || script.first.starts_with("0021");
    });
    auto set = migrator_for(scripts);
    auto db  = raw_open(dir.path());
    REQUIRE(set.run(db).has_value());
    REQUIRE(sqlite3_exec(db.native_handle(),
                         "insert into turn_progress values ('root-1','run-2','act-3','att-1','claude-opus-5-5',4,'text',1,2)",
                         nullptr, nullptr, nullptr) == SQLITE_OK);
  }
  auto opened = store::open_reader(dir.path(), identity);
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto rows = store::turn_progress((*opened)->connection_, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 1);
  CHECK(rows->front().output_tokens_ == 4);
  CHECK(rows->front().vendor_ == "anthropic");
  CHECK(rows->front().text_.empty());
}

// ---------------------------------------------------------------------------
// The model calls of a run tree

namespace {

auto call_of(std::string_view run, std::string_view activity, std::string_view vendor, std::string_view model,
             std::string_view outcome, std::uint64_t latency) -> store::model_call_row {
  auto row           = store::model_call_row{};
  row.run_id_        = run;
  row.caller_run_id_ = "caller-1";
  row.activity_id_   = activity;
  row.attempt_id_    = "1";
  row.kind_          = "model";
  row.vendor_        = vendor;
  row.model_         = model;
  row.outcome_       = outcome;
  row.latency_ms_    = latency;
  row.ended_at_ms_   = 1000 + static_cast<std::int64_t>(latency);
  return row;
}

} // namespace

TEST_CASE("migration 0014 goes down and up again, and its table starts empty", "[store][migrate][model_calls]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_model_call(*db, call_of("root-1", "act-1", "claude", "sonnet", "completed", 10)).has_value());
  CHECK(scalar(*db, "select count(*) from model_calls") == 1);

  auto const set = migrator_for(owned_scripts());
  REQUIRE(set.revert(*db).has_value()); // 0021 first
  REQUIRE(set.revert(*db).has_value()); // then 0020
  REQUIRE(set.revert(*db).has_value()); // then 0019
  REQUIRE(set.revert(*db).has_value()); // then 0018
  REQUIRE(set.revert(*db).has_value()); // then 0017
  REQUIRE(set.revert(*db).has_value()); // then 0016
  REQUIRE(set.revert(*db).has_value()); // then 0015
  auto out = set.revert(*db);
  REQUIRE(out.has_value());
  CHECK(out->value_or(0) == migration_count - 7);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name = 'model_calls'") == 0);
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count - 8);

  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  CHECK(scalar(*db, "select count(*) from model_calls") == 0);
  REQUIRE(store::put_model_call(*db, call_of("root-1", "act-1", "claude", "sonnet", "completed", 10)).has_value());
}

TEST_CASE("a finished call is recorded once, each attempt apart, and read back with what was reported", "[store][model_calls]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto first               = call_of("root-1", "act-1", "anthropic", "claude-opus-5-5", "completed", 120);
  first.input_tokens_      = 50;
  first.output_tokens_     = 8;
  first.cache_read_tokens_ = 0;
  first.cost_usd_          = 0.0125;
  first.billing_           = "api_list_price";
  REQUIRE(store::put_model_call(*db, first).has_value());
  auto retry        = first;
  retry.attempt_id_ = "2";
  REQUIRE(store::put_model_call(*db, retry).has_value());
  REQUIRE(store::put_model_call(*db, call_of("root-2", "act-9", "codex", "gpt", "completed", 5)).has_value());

  auto rows = store::model_calls(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 2);
  auto const& read = rows->front();
  CHECK(read.kind_ == "model");
  CHECK(read.vendor_ == "anthropic");
  CHECK(read.model_ == "claude-opus-5-5");
  CHECK(read.input_tokens_ == 50);
  CHECK(read.cache_read_tokens_ == 0);
  CHECK_FALSE(read.cache_write_tokens_.has_value());
  CHECK(read.cost_usd_ == 0.0125);
  CHECK(read.billing_ == "api_list_price");
  CHECK(read.latency_ms_ == 120);
  CHECK(read.implementation_ == "real");
  CHECK(read.ended_at_ms_ == 1120);
  CHECK((*rows)[1].attempt_id_ == "2");

  SECTION("an attempt ends once") {
    CHECK(store::put_model_call(*db, first).error().code() == store::error_code::record_conflict);
  }
  SECTION("a call with no cost or billing keeps both empty") {
    auto const unpriced = store::model_calls(*db, "root-2");
    REQUIRE(unpriced.has_value());
    REQUIRE(unpriced->size() == 1);
    CHECK_FALSE(unpriced->front().cost_usd_.has_value());
    CHECK_FALSE(unpriced->front().billing_.has_value());
  }
  SECTION("a row outside the bounds is refused and writes nothing") {
    auto bad    = call_of("root-3", "act-1", "claude", "sonnet", "completed", 1);
    bad.vendor_ = "openai";
    CHECK(store::put_model_call(*db, bad).error().code() == store::error_code::invalid_input);
    bad       = call_of("root-3", "act-1", "claude", "sonnet", "completed", 1);
    bad.kind_ = "session";
    CHECK(store::put_model_call(*db, bad).error().code() == store::error_code::invalid_input);
    bad          = call_of("root-3", "act-1", "claude", "sonnet", "completed", 1);
    bad.billing_ = "free";
    CHECK(store::put_model_call(*db, bad).error().code() == store::error_code::invalid_input);
    bad           = call_of("root-3", "act-1", "claude", "sonnet", "completed", 1);
    bad.cost_usd_ = -0.5;
    CHECK(store::put_model_call(*db, bad).error().code() == store::error_code::invalid_input);
    bad                 = call_of("root-3", "act-1", "claude", "sonnet", "completed", 1);
    bad.implementation_ = "dry";
    CHECK(store::put_model_call(*db, bad).error().code() == store::error_code::invalid_input);
    bad = call_of("root-3", "act-1", "claude", "", "completed", 1);
    CHECK(store::put_model_call(*db, bad).error().code() == store::error_code::invalid_input);
    CHECK(store::model_calls(*db, "root-3")->empty());
  }
  SECTION("the table's own checks hold beneath the writer") {
    auto const columns =
        std::string_view{"insert into model_calls (run_id, caller_run_id, activity_id, attempt_id, kind, vendor, "
                         "model, outcome, input_tokens, latency_ms, implementation, ended_at_ms) values "};
    auto const insert = [&](std::string_view values) {
      auto const sql = std::string{columns} + std::string{values};
      return sqlite3_exec(db->native_handle(), sql.c_str(), nullptr, nullptr, nullptr);
    };
    CHECK(insert("('r','c','a','1','model','claude','m','completed',-1,1,'real',1)") != SQLITE_OK);
    CHECK(insert("('r','c','a','2','model','claude','m','completed',1,1,'dry',1)") != SQLITE_OK);
    CHECK(insert("('r','c','a','3','model','claude','m','completed',1,1,'reuse',1)") == SQLITE_OK);
  }
}

TEST_CASE("a store from before migration 0014 has recorded no model call", "[store][model_calls]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    std::erase_if(scripts, [](auto const& script) {
      return script.first.starts_with("0014") || script.first.starts_with("0015") || script.first.starts_with("0016") ||
             script.first.starts_with("0017") || script.first.starts_with("0018") || script.first.starts_with("0019") ||
             script.first.starts_with("0020") || script.first.starts_with("0021");
    });
    auto set = migrator_for(scripts);
    auto db  = raw_open(dir.path());
    REQUIRE(set.run(db).has_value());
  }
  auto opened = store::open_reader(dir.path(), identity);
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto rows = store::model_calls((*opened)->connection_, "root-1");
  REQUIRE(rows.has_value());
  CHECK(rows->empty());
}

TEST_CASE("model calls are summed by vendor and model, replays apart and free", "[store][model_calls]") {
  auto rows = std::vector<store::model_call_row>{};
  auto add  = [&](std::string_view vendor, std::string_view model, std::string_view outcome, std::uint64_t latency,
                  std::optional<double> cost, std::optional<std::uint64_t> input) {
    auto row          = call_of("root-1", std::format("act-{}", rows.size()), vendor, model, outcome, latency);
    row.cost_usd_     = cost;
    row.input_tokens_ = input;
    rows.push_back(row);
  };
  add("claude", "sonnet", "completed", 100, 0.5, 10);
  add("claude", "sonnet", "completed", 300, 0.25, 20);
  add("claude", "sonnet", "invalid_output", 200, 0.25, std::nullopt);
  add("claude", "sonnet", "completed", 400, 0.25, 5);
  add("codex", "gpt", "completed", 50, std::nullopt, 7);
  add("codex", "gpt", "completed", 70, std::nullopt, 8);
  auto replayed            = call_of("root-1", "act-r", "claude", "sonnet", "completed", 1);
  replayed.implementation_ = "replay";
  replayed.cost_usd_       = 99.0;
  replayed.input_tokens_   = 1000;
  rows.push_back(replayed);
  auto only            = call_of("root-1", "act-o", "anthropic", "claude-opus-5-5", "completed", 1);
  only.implementation_ = "replay";
  rows.push_back(only);

  auto const metrics = store::summarize_model_calls(rows);
  REQUIRE(metrics.groups_.size() == 3);
  auto const& api = metrics.groups_[0];
  CHECK(api.vendor_ == "anthropic");
  CHECK(api.calls_ == 0);
  CHECK(api.replayed_calls_ == 1);
  CHECK_FALSE(api.latency_p50_ms_.has_value());

  auto const& claude = metrics.groups_[1];
  CHECK(claude.vendor_ == "claude");
  CHECK(claude.model_ == "sonnet");
  CHECK(claude.calls_ == 4);
  CHECK(claude.replayed_calls_ == 1);
  CHECK(claude.outcomes_.at("completed") == 3);
  CHECK(claude.outcomes_.at("invalid_output") == 1);
  CHECK(claude.input_tokens_ == 35);
  CHECK_FALSE(claude.output_tokens_.has_value());
  CHECK(claude.cost_usd_ == 1.25);
  CHECK(claude.unpriced_calls_ == 0);
  // Nearest rank over 100, 200, 300 and 400: p50 is the 2nd, p95 the 4th.
  CHECK(claude.latency_p50_ms_ == 200);
  CHECK(claude.latency_p95_ms_ == 400);

  auto const& codex = metrics.groups_[2];
  CHECK(codex.calls_ == 2);
  CHECK(codex.unpriced_calls_ == 2);
  CHECK(codex.cost_usd_ == 0.0);
  CHECK(codex.latency_p50_ms_ == 50);
  CHECK(codex.latency_p95_ms_ == 70);

  CHECK(metrics.total_.calls_ == 6);
  CHECK(metrics.total_.replayed_calls_ == 2);
  CHECK(metrics.total_.cost_usd_ == 1.25);
  CHECK(metrics.total_.unpriced_calls_ == 2);
  CHECK(metrics.total_.input_tokens_ == 50);

  auto const none = store::summarize_model_calls({});
  CHECK(none.groups_.empty());
  CHECK(none.total_.calls_ == 0);
}

namespace {

auto eval_score_pass(std::string name, bool passed) -> store::eval_score {
  auto score    = store::eval_score{};
  score.name_   = std::move(name);
  score.kind_   = "pass";
  score.passed_ = passed;
  score.met_    = passed;
  return score;
}

auto eval_case_of(std::string name, std::string verdict, std::vector<store::eval_score> scores = {}) -> store::eval_case {
  auto value     = store::eval_case{};
  value.name_    = std::move(name);
  value.verdict_ = std::move(verdict);
  value.scores_  = std::move(scores);
  return value;
}

auto eval_summary_of() -> store::eval_summary {
  auto value         = store::eval_summary{};
  value.mode_        = "replay";
  value.cases_       = 3;
  value.passed_      = 1;
  value.failed_      = 1;
  value.errors_      = 0;
  value.skipped_     = 1;
  value.eval_sha256_ = std::string(64, 'a');
  value.case_files_  = {{"one.json", std::string(64, 'b')}};
  return value;
}

} // namespace

TEST_CASE("migration 0015 goes down and up again, and its tables start empty", "[store][migrate][eval]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(
      store::put_eval_case(*db, "root-1", "writer-1", 1, eval_case_of("a", "pass", {eval_score_pass("s", true)})).has_value());
  CHECK(scalar(*db, "select count(*) from eval_cases") == 1);

  auto const set = migrator_for(owned_scripts());
  REQUIRE(set.revert(*db).has_value()); // 0021 first
  REQUIRE(set.revert(*db).has_value()); // then 0020
  REQUIRE(set.revert(*db).has_value()); // then 0019
  REQUIRE(set.revert(*db).has_value()); // then 0018
  REQUIRE(set.revert(*db).has_value()); // then 0017
  REQUIRE(set.revert(*db).has_value()); // then 0016
  auto out = set.revert(*db);
  REQUIRE(out.has_value());
  CHECK(out->value_or(0) == migration_count - 6);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('eval_cases', 'eval_summaries')") == 0);

  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from eval_cases") == 0);
  CHECK(scalar(*db, "select count(*) from eval_summaries") == 0);
}

TEST_CASE("an eval's cases and summary are recorded once and read back in order", "[store][eval]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto const second = eval_case_of("second", "fail", {eval_score_pass("holds", false)});
  auto const first  = eval_case_of("first", "pass", {eval_score_pass("holds", true)});
  REQUIRE(store::put_eval_case(*db, "root-1", "writer-1", 2, second).has_value());
  auto put = store::put_eval_case(*db, "root-1", "writer-1", 1, first);
  REQUIRE(put.has_value());
  CHECK(put->created_);

  SECTION("the same case again changes nothing") {
    auto again = store::put_eval_case(*db, "root-1", "writer-1", 1, first);
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(scalar(*db, "select count(*) from eval_cases") == 2);
  }
  SECTION("another case in the same place is a conflict and changes nothing") {
    auto refused = store::put_eval_case(*db, "root-1", "writer-1", 1, second);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == store::error_code::record_conflict);
    auto rows = store::list_eval_cases(*db, "root-1");
    REQUIRE(rows.has_value());
    CHECK(rows->at(0).content_.name_ == "first");
  }
  SECTION("a case's own run is part of its digest and reads back; a case with none reads back with none") {
    auto const run = [&](std::string id) {
      auto value         = first;
      value.case_run_id_ = std::move(id);
      return value;
    };
    REQUIRE(store::put_eval_case(*db, "root-1", "writer-1", 3, run("child-3")).has_value());
    auto again = store::put_eval_case(*db, "root-1", "writer-1", 3, run("child-3"));
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    auto other = store::put_eval_case(*db, "root-1", "writer-1", 3, run("child-4"));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK_FALSE(store::put_eval_case(*db, "root-1", "writer-1", 4, run("")).has_value());
    CHECK_FALSE(store::put_eval_case(*db, "root-1", "writer-1", 4, run(std::string(129, 'x'))).has_value());
    auto rows = store::list_eval_cases(*db, "root-1");
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 3);
    CHECK_FALSE(rows->at(0).content_.case_run_id_.has_value());
    CHECK(rows->at(2).position_ == 3);
    CHECK(rows->at(2).content_.case_run_id_ == std::optional<std::string>{"child-3"});
  }
  SECTION("the places run from 1 to 64") {
    CHECK_FALSE(store::put_eval_case(*db, "root-1", "writer-1", 0, first).has_value());
    CHECK_FALSE(store::put_eval_case(*db, "root-1", "writer-1", 65, first).has_value());
    CHECK(store::put_eval_case(*db, "root-1", "writer-1", 64, first).has_value());
  }

  auto rows = store::list_eval_cases(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() >= 2);
  CHECK(rows->at(0).position_ == 1);
  CHECK(rows->at(0).content_.name_ == "first");
  CHECK(rows->at(0).content_.scores_.at(0).met_);
  CHECK(rows->at(1).content_.verdict_ == "fail");
  auto none = store::list_eval_cases(*db, "root-2");
  REQUIRE(none.has_value());
  CHECK(none->empty());

  REQUIRE(store::put_eval_summary(*db, "root-1", "writer-1", eval_summary_of()).has_value());
  auto summary = store::get_eval_summary(*db, "root-1");
  REQUIRE(summary.has_value());
  REQUIRE(summary->has_value());
  CHECK((*summary)->content_.cases_ == 3);
  CHECK((*summary)->content_.case_files_.at("one.json") == std::string(64, 'b'));
  CHECK_FALSE((*summary)->content_.recordings_sha256_.has_value());
  auto other    = eval_summary_of();
  other.passed_ = 2;
  other.failed_ = 0;
  auto refused  = store::put_eval_summary(*db, "root-1", "writer-1", other);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == store::error_code::record_conflict);
}

TEST_CASE("an eval record that breaks a rule is refused before it is written", "[store][eval]") {
  SECTION("a pass verdict needs every scorer met") {
    CHECK_FALSE(store::validate(eval_case_of("a", "pass", {eval_score_pass("s", false)})).has_value());
  }
  SECTION("a fail verdict needs one unmet scorer") {
    CHECK_FALSE(store::validate(eval_case_of("a", "fail", {eval_score_pass("s", true)})).has_value());
  }
  SECTION("a skipped case has no scores") {
    CHECK_FALSE(store::validate(eval_case_of("a", "skipped", {eval_score_pass("s", true)})).has_value());
    CHECK(store::validate(eval_case_of("a", "skipped")).has_value());
  }
  SECTION("a score is from 0 to 1 and met agrees with its threshold") {
    auto score       = store::eval_score{};
    score.name_      = "s";
    score.kind_      = "score";
    score.score_     = 0.4;
    score.threshold_ = 0.5;
    score.met_       = true;
    CHECK_FALSE(store::validate(eval_case_of("a", "pass", {score})).has_value());
    score.met_ = false;
    CHECK(store::validate(eval_case_of("a", "fail", {score})).has_value());
    score.score_ = 1.5;
    CHECK_FALSE(store::validate(eval_case_of("a", "fail", {score})).has_value());
  }
  SECTION("an unknown verdict, an empty name and too long a note") {
    CHECK_FALSE(store::validate(eval_case_of("a", "maybe")).has_value());
    CHECK_FALSE(store::validate(eval_case_of("", "pass")).has_value());
    auto noted  = eval_case_of("a", "error");
    noted.note_ = std::string(store::max_eval_note_bytes + 1, 'x');
    CHECK_FALSE(store::validate(noted).has_value());
  }
  SECTION("a summary's counts add up to its cases and its digests are hex") {
    auto summary    = eval_summary_of();
    summary.passed_ = 2;
    CHECK_FALSE(store::validate(summary).has_value());
    summary       = eval_summary_of();
    summary.mode_ = "elsewhere";
    CHECK_FALSE(store::validate(summary).has_value());
    summary              = eval_summary_of();
    summary.eval_sha256_ = "XYZ";
    CHECK_FALSE(store::validate(summary).has_value());
    CHECK(store::validate(eval_summary_of()).has_value());
  }
}

TEST_CASE("a store from before migration 0015 has recorded no eval", "[store][eval]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    std::erase_if(scripts, [](auto const& script) {
      return script.first.starts_with("0015") || script.first.starts_with("0016") || script.first.starts_with("0017") ||
             script.first.starts_with("0018") || script.first.starts_with("0019") || script.first.starts_with("0020") ||
             script.first.starts_with("0021");
    });
    auto set = migrator_for(scripts);
    auto db  = raw_open(dir.path());
    REQUIRE(set.run(db).has_value());
  }
  auto opened = store::open_reader(dir.path(), identity);
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto rows = store::list_eval_cases((*opened)->connection_, "root-1");
  REQUIRE(rows.has_value());
  CHECK(rows->empty());
  auto summary = store::get_eval_summary((*opened)->connection_, "root-1");
  REQUIRE(summary.has_value());
  CHECK_FALSE(summary->has_value());
}

TEST_CASE("migration 0016 keeps the model calls going up, drops the reused ones going down and starts its tables empty",
          "[store][migrate][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_model_call(*db, call_of("root-1", "act-1", "claude", "sonnet", "completed", 10)).has_value());
  auto reused                = call_of("root-1", "act-2", "claude", "sonnet", "completed", 0);
  reused.implementation_     = "reuse";
  reused.source_run_id_      = "earlier-1";
  reused.source_activity_id_ = "earlier-act";
  REQUIRE(store::put_model_call(*db, reused).has_value());
  REQUIRE(store::put_start_choices(*db, {.principal_ = "alice", .request_key_ = "key-1"}).has_value());
  REQUIRE(store::put_call_state(*db, {.root_run_id_  = "root-1",
                                      .run_id_       = "run-1",
                                      .activity_id_  = "act-1",
                                      .base_commit_  = std::string(40, 'b'),
                                      .state_commit_ = std::string(40, 'a'),
                                      .store_path_   = "/states/root-1.git",
                                      .sequence_     = 1})
              .has_value());

  auto const set = migrator_for(owned_scripts());
  REQUIRE(set.revert(*db).has_value()); // 0021 first
  REQUIRE(set.revert(*db).has_value()); // then 0020
  REQUIRE(set.revert(*db).has_value()); // then 0019
  REQUIRE(set.revert(*db).has_value()); // then 0018
  REQUIRE(set.revert(*db).has_value()); // then 0017
  auto out = set.revert(*db);
  REQUIRE(out.has_value());
  CHECK(out->value_or(0) == migration_count - 5);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('start_choices', 'call_states', 'resume_notes')") == 0);
  CHECK(scalar(*db, "select count(*) from model_calls") == 1);

  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  CHECK(scalar(*db, "select count(*) from model_calls") == 1);
  CHECK(scalar(*db, "select count(*) from start_choices") == 0);
  CHECK(scalar(*db, "select count(*) from call_states") == 0);
  CHECK(scalar(*db, "select count(*) from resume_notes") == 0);
}

TEST_CASE("migration 0017 keeps every model call going up, and a Codex row of the new billing goes back to tokens only",
          "[store][migrate][model_calls]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto claude      = call_of("root-1", "act-1", "claude", "sonnet", "completed", 10);
  claude.billing_  = "cli_reported";
  claude.cost_usd_ = 0.25;
  REQUIRE(store::put_model_call(*db, claude).has_value());
  for (auto const* billing : {"codex_list_price_estimate", "codex_unpriced", "subscription"}) {
    auto row      = call_of("root-1", std::string{"act-"} + billing, "codex", "gpt-6-luna", "completed", 10);
    row.billing_  = billing;
    row.cost_usd_ = std::string_view{billing} == "codex_unpriced" ? std::nullopt : std::optional{0.5};
    REQUIRE(store::put_model_call(*db, row).has_value());
  }
  auto bad     = call_of("root-1", "act-bad", "codex", "gpt-6-luna", "completed", 10);
  bad.billing_ = "invented";
  CHECK_FALSE(store::put_model_call(*db, bad).has_value());

  auto const set = migrator_for(owned_scripts());
  REQUIRE(set.revert(*db).has_value()); // 0021 first
  REQUIRE(set.revert(*db).has_value()); // then 0020
  REQUIRE(set.revert(*db).has_value()); // then 0019
  REQUIRE(set.revert(*db).has_value()); // then 0018
  auto out = set.revert(*db);
  REQUIRE(out.has_value());
  CHECK(out->value_or(0) == migration_count - 4);
  CHECK(scalar(*db, "select count(*) from model_calls") == 4);
  CHECK(scalar(*db, "select count(*) from model_calls where billing = 'tokens_only' and cost_usd is null") == 3);
  CHECK(scalar(*db, "select count(*) from model_calls where billing = 'cli_reported' and cost_usd = 0.25") == 1);

  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  CHECK(scalar(*db, "select count(*) from model_calls") == 4);
  auto subscription      = call_of("root-1", "act-new", "codex", "gpt-6-luna", "completed", 10);
  subscription.billing_  = "subscription";
  subscription.cost_usd_ = 0.0;
  REQUIRE(store::put_model_call(*db, subscription).has_value());
}

TEST_CASE("migration 0018 keeps every call state going up and loses only the names of the calls that answered them going down",
          "[store][migrate][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const state = [](std::string activity, char commit, std::uint64_t sequence) {
    return store::call_state_row{.root_run_id_  = "root-1",
                                 .run_id_       = "run-1",
                                 .activity_id_  = std::move(activity),
                                 .base_commit_  = std::string(40, 'b'),
                                 .state_commit_ = std::string(40, commit),
                                 .store_path_   = "/states/root-1.git",
                                 .sequence_     = sequence};
  };
  REQUIRE(store::put_call_state(*db, state("act-1", 'a', 1)).has_value());
  auto answered                = state("act-2", 'c', 2);
  answered.source_run_id_      = "earlier-1";
  answered.source_activity_id_ = "earlier-act";
  REQUIRE(store::put_call_state(*db, answered).has_value());

  auto const set = migrator_for(owned_scripts());
  REQUIRE(set.revert(*db).has_value()); // 0021 first
  REQUIRE(set.revert(*db).has_value()); // then 0020
  REQUIRE(set.revert(*db).has_value()); // then 0019
  auto out = set.revert(*db);
  REQUIRE(out.has_value());
  CHECK(out->value_or(0) == migration_count - 3);
  CHECK(scalar(*db, "select count(*) from call_states") == 2);
  CHECK(scalar(*db, "select count(*) from pragma_table_info('call_states') where name like 'source_%'") == 0);
  CHECK(scalar(*db, "select count(*) from call_states where activity_id = 'act-2' and state_commit = '" + std::string(40, 'c') +
                        "'") == 1);

  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  CHECK(scalar(*db, "select count(*) from call_states") == 2);
  CHECK(scalar(*db, "select count(*) from call_states where source_run_id is null and source_activity_id is null") == 2);
  REQUIRE(store::put_call_state(*db, state("act-3", 'd', 3)).has_value());
}

TEST_CASE("a call state names the call of the earlier run that answered it, or none, and both names or neither",
          "[store][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const state = [](std::string activity, char commit, std::uint64_t sequence) {
    return store::call_state_row{.root_run_id_  = "root-1",
                                 .run_id_       = "run-1",
                                 .activity_id_  = std::move(activity),
                                 .base_commit_  = std::string(40, 'b'),
                                 .state_commit_ = std::string(40, commit),
                                 .store_path_   = "/states/root-1.git",
                                 .sequence_     = sequence};
  };
  REQUIRE(store::put_call_state(*db, state("act-1", 'a', 1)).has_value());
  auto answered                = state("act-2", 'c', 2);
  answered.source_run_id_      = "earlier-1";
  answered.source_activity_id_ = "earlier-act";
  REQUIRE(store::put_call_state(*db, answered).has_value());
  // The same row again is a no-op.
  CHECK(store::put_call_state(*db, answered).has_value());

  auto rows = store::call_states(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 2);
  CHECK_FALSE(rows->at(0).source_run_id_.has_value());
  CHECK_FALSE(rows->at(0).source_activity_id_.has_value());
  CHECK(rows->at(1).source_run_id_ == std::optional<std::string>{"earlier-1"});
  CHECK(rows->at(1).source_activity_id_ == std::optional<std::string>{"earlier-act"});

  auto half           = state("act-3", 'd', 3);
  half.source_run_id_ = "earlier-1";
  CHECK(store::put_call_state(*db, half).error().code() == store::error_code::invalid_input);
  auto empty                = state("act-3", 'd', 3);
  empty.source_run_id_      = "";
  empty.source_activity_id_ = "earlier-act";
  CHECK(store::put_call_state(*db, empty).error().code() == store::error_code::invalid_input);
  auto long_name                = state("act-3", 'd', 3);
  long_name.source_run_id_      = std::string(129, 'r');
  long_name.source_activity_id_ = "earlier-act";
  CHECK(store::put_call_state(*db, long_name).error().code() == store::error_code::invalid_input);
  CHECK(scalar(*db, "select count(*) from call_states") == 2);
}

TEST_CASE("a store from before migration 0018 reads its call states with no source", "[store][resume]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    std::erase_if(scripts, [](auto const& script) {
      return script.first.starts_with("0018") || script.first.starts_with("0019") || script.first.starts_with("0020") ||
             script.first.starts_with("0021");
    });
    auto set = migrator_for(scripts);
    auto db  = raw_open(dir.path());
    REQUIRE(set.run(db).has_value());
    run(db, "insert into call_states (root_run_id, run_id, activity_id, base_commit, state_commit, store_path, sequence, "
            "recorded_at_ms) values ('root-1', 'run-1', 'act-1', '" +
                std::string(40, 'b') + "', '" + std::string(40, 'a') + "', '/states/root-1.git', 1, 5)");
  }
  auto opened = store::open_reader(dir.path(), identity);
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto rows = store::call_states((*opened)->connection_, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 1);
  CHECK_FALSE(rows->front().source_run_id_.has_value());
  CHECK_FALSE(rows->front().source_activity_id_.has_value());
}

TEST_CASE("a reused call names the call that answered it, and no other call does", "[store][model_calls][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto reused                = call_of("root-1", "act-1", "codex", "gpt-5", "completed", 0);
  reused.implementation_     = "reuse";
  reused.source_run_id_      = "earlier-1";
  reused.source_activity_id_ = "earlier-act";
  reused.cost_usd_           = 0.0;
  REQUIRE(store::put_model_call(*db, reused).has_value());
  auto const rows = store::model_calls(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 1);
  CHECK(rows->front().implementation_ == "reuse");
  CHECK(rows->front().source_run_id_ == "earlier-1");
  CHECK(rows->front().source_activity_id_ == "earlier-act");

  auto bad            = call_of("root-2", "act-1", "codex", "gpt-5", "completed", 1);
  bad.implementation_ = "reuse";
  CHECK(store::put_model_call(*db, bad).error().code() == store::error_code::invalid_input);
  bad                     = call_of("root-2", "act-1", "codex", "gpt-5", "completed", 1);
  bad.source_run_id_      = "earlier-1";
  bad.source_activity_id_ = "earlier-act";
  CHECK(store::put_model_call(*db, bad).error().code() == store::error_code::invalid_input);
  CHECK(store::model_calls(*db, "root-2")->empty());

  SECTION("a reused call is counted apart and adds nothing") {
    auto real       = call_of("root-1", "act-3", "codex", "gpt-5", "completed", 40);
    real.cost_usd_  = 1.5;
    auto       all  = std::vector<store::model_call_row>{real, reused};
    auto const sums = store::summarize_model_calls(all);
    CHECK(sums.total_.calls_ == 1);
    CHECK(sums.total_.reused_calls_ == 1);
    CHECK(sums.total_.cost_usd_ == 1.5);
    CHECK(sums.total_.replayed_calls_ == 0);
  }
}

TEST_CASE("a start's choices are recorded once under its principal and key and read back", "[store][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto row                      = store::start_choices_row{.principal_ = "alice", .request_key_ = "key-1"};
  row.resume_run_id_            = "earlier-run";
  row.models_.vendors_["codex"] = "gpt-5";
  row.models_.models_["sonnet"] = "claude-haiku-4-5";
  REQUIRE(store::put_start_choices(*db, row).has_value());
  CHECK(store::put_start_choices(*db, row).has_value()); // a start sent twice is one start

  auto found = store::find_start_choices(*db, "alice", "key-1");
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  CHECK((*found)->resume_run_id_ == "earlier-run");
  CHECK((*found)->models_ == row.models_);
  CHECK((*found)->created_at_ms_ > 0);

  CHECK_FALSE(store::find_start_choices(*db, "bob", "key-1")->has_value());
  CHECK_FALSE(store::find_start_choices(*db, "alice", "key-2")->has_value());

  auto other                      = row;
  other.models_.vendors_["codex"] = "gpt-6";
  CHECK(store::put_start_choices(*db, other).error().code() == store::error_code::record_conflict);
  other = row;
  other.resume_run_id_.reset();
  CHECK(store::put_start_choices(*db, other).error().code() == store::error_code::record_conflict);

  SECTION("a choice with no resume and no model reads back empty") {
    REQUIRE(store::put_start_choices(*db, {.principal_ = "alice", .request_key_ = "key-3"}).has_value());
    auto const plain = store::find_start_choices(*db, "alice", "key-3");
    REQUIRE(plain.has_value());
    REQUIRE(plain->has_value());
    CHECK_FALSE((*plain)->resume_run_id_.has_value());
    CHECK((*plain)->models_.empty());
  }
  SECTION("bad input is refused") {
    auto bad       = row;
    bad.principal_ = "";
    CHECK(store::put_start_choices(*db, bad).error().code() == store::error_code::invalid_input);
    bad              = row;
    bad.request_key_ = std::string(257, 'k');
    CHECK(store::put_start_choices(*db, bad).error().code() == store::error_code::invalid_input);
    bad                            = row;
    bad.models_.vendors_["claude"] = "";
    CHECK(store::put_start_choices(*db, bad).error().code() == store::error_code::invalid_input);
    bad = row;
    for (auto index = 0; index < 33; ++index) {
      bad.models_.models_[std::format("old-{}", index)] = "new";
    }
    CHECK(store::put_start_choices(*db, bad).error().code() == store::error_code::invalid_input);
    CHECK_FALSE(store::find_start_choices(*db, "alice", "key-9")->has_value());
  }
}

TEST_CASE("a call's worktree state is recorded once and read back in the order of its sequence", "[store][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto const state = [](std::string_view activity, char digit, std::uint64_t sequence, std::int64_t at) {
    return store::call_state_row{.root_run_id_    = "root-1",
                                 .run_id_         = "run-1",
                                 .activity_id_    = std::string{activity},
                                 .base_commit_    = std::string(40, 'b'),
                                 .state_commit_   = std::string(40, digit),
                                 .store_path_     = "/states/root-1.git",
                                 .sequence_       = sequence,
                                 .recorded_at_ms_ = at};
  };
  // Two states recorded in the same millisecond, the later one first: the sequence tells them apart.
  REQUIRE(store::put_call_state(*db, state("act-2", 'd', 2, 100)).has_value());
  REQUIRE(store::put_call_state(*db, state("act-1", 'a', 1, 100)).has_value());
  CHECK(store::put_call_state(*db, state("act-1", 'a', 1, 100)).has_value());
  CHECK(store::put_call_state(*db, state("act-1", 'c', 1, 100)).error().code() == store::error_code::record_conflict);
  auto bad          = state("act-3", 'd', 3, 300);
  bad.state_commit_ = "HEAD";
  CHECK(store::put_call_state(*db, bad).error().code() == store::error_code::invalid_input);
  bad             = state("act-3", 'd', 3, 300);
  bad.store_path_ = "relative/store.git";
  CHECK(store::put_call_state(*db, bad).error().code() == store::error_code::invalid_input);
  CHECK(store::put_call_state(*db, state("act-3", 'd', 0, 300)).error().code() == store::error_code::invalid_input);

  auto rows = store::call_states(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 2);
  CHECK(rows->at(0).activity_id_ == "act-1");
  CHECK(rows->at(0).store_path_ == "/states/root-1.git");
  CHECK(rows->at(0).sequence_ == 1);
  CHECK(rows->at(1).activity_id_ == "act-2");
  CHECK(store::call_states(*db, "root-2")->empty());
}

TEST_CASE("a resumed run's notes are kept for each call and kind, the last one standing", "[store][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto note = store::resume_note_row{.root_run_id_    = "root-1",
                                     .run_id_         = "run-1",
                                     .activity_id_    = "act-1",
                                     .kind_           = "miss",
                                     .reason_         = "input_changed",
                                     .detail_         = "the prompt changed",
                                     .recorded_at_ms_ = 10};
  REQUIRE(store::put_resume_note(*db, note).has_value());
  note.reason_ = "source_failed";
  REQUIRE(store::put_resume_note(*db, note).has_value());
  note.kind_           = "mixed_state";
  note.reason_         = "parallel_group";
  note.recorded_at_ms_ = 20;
  REQUIRE(store::put_resume_note(*db, note).has_value());

  auto rows = store::resume_notes(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 2);
  CHECK(rows->at(0).kind_ == "miss");
  CHECK(rows->at(0).reason_ == "source_failed");
  CHECK(rows->at(1).kind_ == "mixed_state");

  note.kind_ = "other";
  CHECK(store::put_resume_note(*db, note).error().code() == store::error_code::invalid_input);
  note.kind_   = "miss";
  note.detail_ = std::string(513, 'x');
  CHECK(store::put_resume_note(*db, note).error().code() == store::error_code::invalid_input);
}

TEST_CASE("a miss note keeps where the call stands, and no other note may", "[store][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto note = store::resume_note_row{.root_run_id_ = "root-1",
                                     .run_id_      = "run-1",
                                     .activity_id_ = "act-1",
                                     .kind_        = "miss",
                                     .reason_      = "input_changed",
                                     .detail_      = "the prompt changed",
                                     .position_    = R"([["phase-1.parallel-1","item-2",true],["phase-1.agent-1","0",false]])"};
  REQUIRE(store::put_resume_note(*db, note).has_value());
  note.activity_id_ = "act-2";
  note.reason_      = "after_earlier_miss";
  note.position_.clear();
  REQUIRE(store::put_resume_note(*db, note).has_value());

  auto rows = store::resume_notes(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 2);
  CHECK(rows->at(0).position_ == R"([["phase-1.parallel-1","item-2",true],["phase-1.agent-1","0",false]])");
  CHECK(rows->at(1).position_.empty());

  note.kind_     = "mixed_state";
  note.position_ = "[]";
  CHECK(store::put_resume_note(*db, note).error().code() == store::error_code::invalid_input);
  note.kind_     = "miss";
  note.position_ = std::string(16385, 'x');
  CHECK(store::put_resume_note(*db, note).error().code() == store::error_code::invalid_input);
}

TEST_CASE("a miss that holds a place is not overwritten by a later note of the call, and a note without one is",
          "[store][resume]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto note = store::resume_note_row{.root_run_id_    = "root-1",
                                     .run_id_         = "run-1",
                                     .activity_id_    = "act-1",
                                     .kind_           = "miss",
                                     .reason_         = "input_changed",
                                     .detail_         = "the prompt changed",
                                     .position_       = R"([["phase-1.agent-1","0",false]])",
                                     .recorded_at_ms_ = 10};
  REQUIRE(store::put_resume_note(*db, note).has_value());
  // The call is made again: its second note has no place, and the first stays.
  note.reason_ = "after_earlier_miss";
  note.detail_ = "an earlier call was not answered";
  note.position_.clear();
  note.recorded_at_ms_ = 20;
  REQUIRE(store::put_resume_note(*db, note).has_value());
  // A note without a place is replaced, by one with or without it.
  note.activity_id_ = "act-2";
  REQUIRE(store::put_resume_note(*db, note).has_value());
  note.reason_   = "no_source_call";
  note.position_ = R"([["phase-1.agent-2","0",false]])";
  REQUIRE(store::put_resume_note(*db, note).has_value());

  auto rows = store::resume_notes(*db, "root-1");
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 2);
  CHECK(rows->at(0).activity_id_ == "act-1");
  CHECK(rows->at(0).reason_ == "input_changed");
  CHECK(rows->at(0).position_ == R"([["phase-1.agent-1","0",false]])");
  CHECK(rows->at(0).recorded_at_ms_ == 10);
  CHECK(rows->at(1).activity_id_ == "act-2");
  CHECK(rows->at(1).reason_ == "no_source_call");
  CHECK(rows->at(1).position_ == R"([["phase-1.agent-2","0",false]])");
}

TEST_CASE("a store from before migration 0016 has no start choices, call states or notes", "[store][resume]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    std::erase_if(scripts, [](auto const& script) {
      return script.first.starts_with("0016") || script.first.starts_with("0017") || script.first.starts_with("0018") ||
             script.first.starts_with("0019") || script.first.starts_with("0020") || script.first.starts_with("0021");
    });
    auto set = migrator_for(scripts);
    auto db  = raw_open(dir.path());
    REQUIRE(set.run(db).has_value());
  }
  auto opened = store::open_reader(dir.path(), identity);
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto& connection = (*opened)->connection_;
  auto  choices    = store::find_start_choices(connection, "alice", "key-1");
  REQUIRE(choices.has_value());
  CHECK_FALSE(choices->has_value());
  CHECK(store::call_states(connection, "root-1")->empty());
  CHECK(store::resume_notes(connection, "root-1")->empty());
  CHECK(store::model_calls(connection, "root-1")->empty());
}

namespace {

constexpr auto publication_block = std::string_view{"Publish acme/widgets\nbase main\nbranch centurion/change\n"};

auto sample_publication(char head = 'a') -> store::publication {
  return store::publication{.publication_id_ = std::string(64, 'e'),
                            .step_key_       = "phase-1.publish",
                            .owner_          = "acme",
                            .repo_           = "widgets",
                            .base_           = "main",
                            .merge_base_     = std::string(40, 'b'),
                            .branch_         = "centurion/change",
                            .head_           = std::string(40, head),
                            .commit_count_   = 2,
                            .title_          = "Add the widget",
                            .body_           = "A body.\n",
                            .block_          = std::string{publication_block}};
}

auto publishing_gate() -> store::gate {
  return store::gate{
      .name_ = "pr", .summary_ = std::format("Approve?\n{}", publication_block), .answers_ = {"approve", "reject"}};
}

/// A publishing gate approved by the owner under `publish`, delivered.
void approve_publication(store::database& db, std::string_view action = "publish", bool deliver = true) {
  auto const acted = owner_attempt(db, action, "approve-1");
  auto       given = store::put_gate_answer(db, "root", "writer", gate_key, sample_answer("answer-1", "approve"), acted);
  REQUIRE(given.has_value());
  REQUIRE(store::put_gate_settlement(db, "root", "writer", gate_key,
                                     store::gate_settlement{.answer_id_ = "answer-1", .decision_ = "approve"})
              .has_value());
  if (deliver) {
    REQUIRE(store::set_action_state(db, "root", "gate_answer", store::gate_answer_record_key("writer", gate_key, "answer-1"),
                                    store::action_state::delivered)
                .has_value());
  }
}

} // namespace

TEST_CASE("a publication is recorded once and read back", "[store][publication]") {
  directory const dir;
  auto            db = opened(dir);

  auto first = store::put_publication(db, "root", sample_publication());
  REQUIRE(first.has_value());
  CHECK(first->created_);
  auto again = store::put_publication(db, "root", sample_publication());
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  auto found = store::get_publication(db, "root", std::string(64, 'e'));
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  CHECK((*found)->content_.title_ == "Add the widget");
  CHECK((*found)->content_.head_ == std::string(40, 'a'));

  SECTION("another head under the same identifier is a conflict") {
    auto changed = store::put_publication(db, "root", sample_publication('c'));
    REQUIRE_FALSE(changed.has_value());
    CHECK(changed.error().code() == store::error_code::record_conflict);
  }
  SECTION("another root run has none") {
    auto other = store::get_publication(db, "other-root", std::string(64, 'e'));
    REQUIRE(other.has_value());
    CHECK_FALSE(other->has_value());
  }
  SECTION("a publication that breaks its bounds is refused") {
    auto bad          = sample_publication();
    bad.commit_count_ = 65;
    CHECK_FALSE(store::put_publication(db, "root", bad).has_value());
    bad        = sample_publication();
    bad.title_ = "two\nlines";
    CHECK_FALSE(store::put_publication(db, "root", bad).has_value());
    bad       = sample_publication();
    bad.head_ = "HEAD";
    CHECK_FALSE(store::put_publication(db, "root", bad).has_value());
    bad = sample_publication();
    bad.block_.assign(store::max_publication_block_bytes + 1, 'x');
    CHECK_FALSE(store::put_publication(db, "root", bad).has_value());
    CHECK(scalar(db, "select count(*) from publications") == 1);
  }
}

TEST_CASE("a gate that shows a publication holds its block byte for byte", "[store][publication][gate]") {
  directory const dir;
  auto            db = opened(dir);
  REQUIRE(store::put_publication(db, "root", sample_publication()).has_value());
  auto const id = std::string(64, 'e');

  auto first = store::put_gate(db, "root", "writer", gate_key, publishing_gate(), id);
  REQUIRE(first.has_value());
  CHECK(first->created_);
  auto shown = store::get_gate_publication(db, "root", "writer", gate_key);
  REQUIRE(shown.has_value());
  CHECK(shown->value_or("") == id);

  SECTION("the same gate again changes nothing") {
    auto again = store::put_gate(db, "root", "writer", gate_key, publishing_gate(), id);
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
  }
  SECTION("the same gate without the link is a conflict") {
    auto plain = store::put_gate(db, "root", "writer", gate_key, publishing_gate());
    REQUIRE_FALSE(plain.has_value());
    CHECK(plain.error().code() == store::error_code::record_conflict);
  }
  SECTION("a summary that lacks the block is refused and writes nothing") {
    auto bare     = publishing_gate();
    bare.summary_ = "Approve?";
    auto refused  = store::put_gate(db, "root", "writer", "phase-2.gate-1", bare, id);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == store::error_code::publication_not_shown);
    CHECK(scalar(db, "select count(*) from gates") == 1);
    CHECK(scalar(db, "select count(*) from gate_publications") == 1);
  }
  SECTION("a summary of a changed block is refused") {
    auto altered     = publishing_gate();
    altered.summary_ = std::format("Approve?\n{}", "Publish acme/widgets\nbase main\nbranch other\n");
    auto refused     = store::put_gate(db, "root", "writer", "phase-2.gate-1", altered, id);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == store::error_code::publication_not_shown);
  }
  SECTION("a publication of another run is refused") {
    auto refused = store::put_gate(db, "other-root", "writer", gate_key, publishing_gate(), id);
    REQUIRE_FALSE(refused.has_value());
    CHECK(scalar(db, "select count(*) from gates where run_id = 'other-root'") == 0);
  }
  SECTION("a summary of 32 KiB is allowed for a publishing gate and not for another") {
    auto padded = publishing_gate();
    padded.summary_ =
        std::string(store::max_publishing_gate_summary_bytes - publication_block.size(), 'x') + std::string{publication_block};
    CHECK(store::put_gate(db, "root", "writer", "phase-2.gate-1", padded, id).has_value());
    auto plain = store::put_gate(db, "root", "writer", "phase-3.gate-1", padded);
    REQUIRE_FALSE(plain.has_value());
    CHECK(plain.error().code() == store::error_code::invalid_input);
  }
}

TEST_CASE("a publication is approved only by a person's publish answer to its own gate", "[store][publication][approval]") {
  directory const dir;
  auto            db = opened(dir);
  auto const      id = std::string(64, 'e');
  using store::approval;
  auto const asked = [&] { return store::publication_approval(db, "root", "writer", gate_key, id); };

  REQUIRE(asked().has_value());
  CHECK(*asked() == approval::publication_unknown);
  REQUIRE(store::put_publication(db, "root", sample_publication()).has_value());
  CHECK(*asked() == approval::gate_unknown);
  REQUIRE(store::put_gate(db, "root", "writer", gate_key, publishing_gate(), id).has_value());
  CHECK(*asked() == approval::not_settled);

  SECTION("an approval under publish that reached the run") {
    approve_publication(db);
    CHECK(*asked() == approval::approved);
  }
  SECTION("an approval whose delivery to the run is still pending is read by its answer") {
    approve_publication(db, "publish", false);
    CHECK(*asked() == approval::approved);
  }
  SECTION("an approval the run refused") {
    approve_publication(db, "publish", false);
    REQUIRE(store::set_action_state(db, "root", "gate_answer", store::gate_answer_record_key("writer", gate_key, "answer-1"),
                                    store::action_state::failed, "run_gone")
                .has_value());
    CHECK(*asked() == approval::not_approved);
  }
  SECTION("an approval under another grant") {
    approve_publication(db, "gate.answer");
    CHECK(*asked() == approval::not_approved);
  }
  SECTION("a rejection") {
    auto const acted = owner_attempt(db, "gate.answer", "reject-1");
    REQUIRE(store::put_gate_answer(db, "root", "writer", gate_key, sample_answer("answer-1", "reject"), acted).has_value());
    REQUIRE(store::put_gate_settlement(db, "root", "writer", gate_key,
                                       store::gate_settlement{.answer_id_ = "answer-1", .decision_ = "reject"})
                .has_value());
    CHECK(*asked() == approval::not_approved);
  }
  SECTION("another gate in the same run") {
    REQUIRE(store::put_gate(db, "root", "writer", "phase-2.gate-1", sample_gate()).has_value());
    auto other = store::publication_approval(db, "root", "writer", "phase-2.gate-1", id);
    REQUIRE(other.has_value());
    CHECK(*other == approval::gate_shows_another);
  }
}

TEST_CASE("a publication's result is written once", "[store][publication]") {
  directory const dir;
  auto            db     = opened(dir);
  auto const      id     = std::string(64, 'e');
  auto const      result = store::publication_result{.pr_number_ = 7,
                                                     .node_id_   = "PR_node",
                                                     .url_       = "https://github.com/acme/widgets/pull/7",
                                                     .head_      = std::string(40, 'a'),
                                                     .branch_    = "centurion/change",
                                                     .outcome_   = "opened"};
  REQUIRE(store::put_publication(db, "root", sample_publication()).has_value());
  CHECK_FALSE(store::get_publication_result(db, "root", id)->has_value());
  auto first = store::put_publication_result(db, "root", id, result);
  REQUIRE(first.has_value());
  CHECK(first->created_);
  auto again = store::put_publication_result(db, "root", id, result);
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  auto read = store::get_publication_result(db, "root", id);
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  CHECK((*read)->pr_number_ == 7);

  auto other       = result;
  other.pr_number_ = 8;
  auto conflict    = store::put_publication_result(db, "root", id, other);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == store::error_code::record_conflict);
}

TEST_CASE("the publish grant belongs to a person", "[store][publication][actor]") {
  directory const dir;
  auto            db    = opened(dir);
  auto const      grant = std::vector<std::string>{"publish"};
  auto            owner = store::actor_for_principal(db, "local");
  REQUIRE(owner.has_value());
  REQUIRE(owner->has_value());
  CHECK((*owner)->holds("publish"));

  auto flow = store::add_actor(db, store::actor_kind::workflow, "pipeline", "pipeline-bundle");
  REQUIRE(flow.has_value());
  auto refused = store::grant_actions(db, flow->first.actor_id_, grant, (*owner)->actor_id_);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == store::error_code::invalid_input);

  auto person = store::add_actor(db, store::actor_kind::person, "reviewer", "reviewer-principal");
  REQUIRE(person.has_value());
  CHECK(store::grant_actions(db, person->first.actor_id_, grant, (*owner)->actor_id_).has_value());
}

TEST_CASE("the migration that adds publications keeps gates, answers, settlements and grants, and reverts",
          "[store][publication][migration]") {
  directory const dir;
  apply_older(dir.path(), 18);
  {
    auto db = raw_open(dir.path());
    run(db, "pragma foreign_keys = on");
    auto const digest = std::string(64, 'd');
    run(db,
        std::format("insert into gates values ('root', 'writer', 'phase-1.gate-1', 'pr', 'Approve?', '[\"approve\"]', 1, '{}'), "
                    "('root', 'writer', 'phase-2.gate-1', 'pr', 'Again?', '[\"approve\"]', 2, '{}')",
                    digest, digest));
    run(db,
        std::format(
            "insert into gate_answers values ('root', 'writer', 'phase-1.gate-1', 'a1', 'i1', 'approve', '', 'local', 3, '{}')",
            digest));
    run(db, std::format("insert into gate_settlements values ('root', 'writer', 'phase-1.gate-1', 'a1', 'approve', 4, '{}')",
                        digest));
    run(db,
        "insert into action_records select 'root', 'gate_answer', 'writer/phase-1.gate-1/a1', actor_id, 'gate.answer', 'local', "
        "'k1', 'delivered', null, 5 from actors where name = 'owner'");
  }
  auto db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(scalar(*db, "select count(*) from gates") == 2);
  CHECK(scalar(*db, "select count(*) from gate_answers") == 1);
  CHECK(scalar(*db, "select count(*) from gate_settlements") == 1);
  CHECK(scalar(*db, "select count(*) from action_records") == 1);
  CHECK(scalar(*db, "select count(*) from action_grants where action = 'publish'") == 1);
  CHECK(scalar(*db, "select count(*) from pragma_foreign_key_check") == 0);

  // A gate may now hold 32 KiB, and an answer may be recorded under publish.
  REQUIRE(store::put_gate(*db, "root", "writer", "phase-3.gate-1",
                          store::gate{.name_ = "pr", .summary_ = std::string(20000, 'x'), .answers_ = {"approve"}})
              .error()
              .code() == store::error_code::invalid_input);
  run(*db, std::format("insert into gates values ('root', 'writer', 'phase-3.gate-1', 'pr', '{}', '[\"approve\"]', 6, '{}')",
                       std::string(20000, 'x'), std::string(64, 'd')));

  auto const set = migrator_for(owned_scripts());
  REQUIRE(set.revert(*db).has_value()); // 0021 first
  REQUIRE(set.revert(*db).has_value()); // then 0020
  auto out = set.revert(*db);
  REQUIRE(out.has_value());
  CHECK(out->value_or(0) == 19);
  CHECK(scalar(*db, "select count(*) from gates") == 2);
  CHECK(scalar(*db, "select count(*) from gate_answers") == 1);
  CHECK(scalar(*db, "select count(*) from gate_settlements") == 1);
  CHECK(scalar(*db, "select count(*) from action_records") == 1);
  CHECK(scalar(*db, "select count(*) from action_grants where action = 'publish'") == 0);
  CHECK(scalar(*db,
               "select count(*) from sqlite_master where name in ('publications', 'gate_publications', 'publication_results')") ==
        0);
  CHECK(scalar(*db, "select count(*) from pragma_foreign_key_check") == 0);
}

TEST_CASE("the gate kinds migration keeps records and gives person approvers the question grant; its revert removes delegates",
          "[store][migrate]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    std::erase_if(scripts,
                  [](auto const& script) { return script.first.starts_with("0020") || script.first.starts_with("0021"); });
    auto set = migrator_for(scripts);
    auto db  = raw_open(dir.path());
    REQUIRE(set.run(db).has_value());
    run(db, "insert into action_records (run_id, record, record_key, actor_id, action, principal, request_key, state, error, "
            "acted_at_ms) select 'root', 'gate_answer', 'old', actor_id, 'gate.answer', 'local', 'k1', 'delivered', null, 5 "
            "from actors where name = 'owner'");
  }
  auto db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(scalar(*db, "select count(*) from action_records where source is null") == 1);
  CHECK(scalar(*db, "select count(*) from action_grants as g inner join actors as a on g.actor_id = a.actor_id "
                    "where a.name = 'owner' and g.action = 'question.answer'") == 1);
  CHECK(scalar(*db, "select count(*) from actors where acts_for is not null") == 0);

  auto const delegate = store::add_actor(*db, store::actor_kind::person, "chat", "chat", "local");
  REQUIRE(delegate.has_value());
  REQUIRE(
      store::grant_actions(*db, delegate->first.actor_id_, std::vector<std::string>{"question.answer"}, delegate->first.actor_id_)
          .has_value());
  run(*db, "insert into action_records (run_id, record, record_key, actor_id, action, principal, request_key, state, error, "
           "acted_at_ms, source) select 'root', 'gate_answer', name, actor_id, 'question.answer', principal, 'k-' || name, "
           "'delivered', null, 6, 'daemon' from actors where kind = 'person'");
  CHECK(scalar(*db, "select count(*) from action_records") == 3);

  auto const set = migrator_for(owned_scripts());
  REQUIRE(set.revert(*db).has_value()); // 0021 first
  auto out = set.revert(*db);
  REQUIRE(out.has_value());
  CHECK(out->value_or(0) == 20);
  CHECK(scalar(*db, "select count(*) from actors where name = 'chat'") == 0);
  CHECK(scalar(*db, "select count(*) from action_grants where action = 'question.answer'") == 0);
  CHECK(scalar(*db, "select count(*) from action_grants where action = 'gate.answer'") == 1);
  CHECK(scalar(*db, "select count(*) from action_records") == 1);
  CHECK(scalar(*db, "select count(*) from action_records where record_key = 'old'") == 1);
  CHECK(scalar(*db, "select count(*) from pragma_foreign_key_check") == 0);
  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from action_records where source is null") == 1);
}

TEST_CASE("a store is given one random mark, which a later open keeps", "[store][migrate]") {
  directory const first;
  directory const second;
  auto const      mark = [](directory const& dir) {
    auto db = store::open_writer(dir.path(), identity);
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from store_marks where length(value) = 32") == 1);
    sqlite::statement statement;
    REQUIRE(statement.prepare(db->native_handle(), "select value from store_marks").has_value());
    REQUIRE(sqlite3_step(statement.get()) == SQLITE_ROW);
    return std::string{reinterpret_cast<char const*>(sqlite3_column_text(statement.get(), 0))};
  };
  auto const one = mark(first);
  CHECK(mark(first) == one);
  CHECK(mark(second) != one);
}

TEST_CASE("the version recorded as last using a database is the newest one", "[store][migrate]") {
  directory const dir;
  for (auto const* version : {"1.9.0", "1.10.0", "1.2.0"}) {
    REQUIRE(store::record_use(dir.path(), identity, version).has_value());
    REQUIRE(store::record_use(dir.path(), identity, version).has_value());
  }
  auto db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(scalar(*db, "select count(*) from version_uses") == 3);
  sqlite::statement statement;
  REQUIRE(statement.prepare(db->native_handle(), store::newest_version_query).has_value());
  REQUIRE(sqlite3_step(statement.get()) == SQLITE_ROW);
  CHECK(std::string{reinterpret_cast<char const*>(sqlite3_column_text(statement.get(), 0))} == "1.10.0");

  // The last to use it is the last row, also after a version that had used it before; still one row each.
  sqlite::statement last;
  REQUIRE(last.prepare(db->native_handle(), store::last_version_query).has_value());
  auto const read = [&] {
    sqlite3_reset(last.get());
    REQUIRE(sqlite3_step(last.get()) == SQLITE_ROW);
    auto out = std::string{reinterpret_cast<char const*>(sqlite3_column_text(last.get(), 0))};
    sqlite3_reset(last.get());
    return out;
  };
  CHECK(read() == "1.2.0");
  // A statement left in a row holds the connection to what it saw.
  sqlite3_reset(statement.get());
  REQUIRE(store::record_use(dir.path(), identity, "1.9.0").has_value());
  CHECK(read() == "1.9.0");
  CHECK(store::recorded(dir.path(), "1.9.0"));
  CHECK_FALSE(store::recorded(dir.path(), "1.10.0"));
  CHECK(scalar(*db, "select count(*) from version_uses") == 3);
}

TEST_CASE("a store is read through a connection that cannot write, whatever its folder is called", "[store][location]") {
  auto const dir    = directory{};
  auto const folder = dir.path("odd ?#% \xc3\xa9");
  fs::create_directories(folder);
  auto const path = folder / "centurion-store.db";
  REQUIRE(store::record_use(path, identity, "1.0").has_value());
  auto const read = store::open_reader(path, identity);
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  CHECK(sqlite3_exec((*read)->connection_.native_handle(), "CREATE TABLE written (x)", nullptr, nullptr, nullptr) ==
        SQLITE_READONLY);
}

TEST_CASE("a version is recorded before the store is migrated", "[store][migrate]") {
  auto const dir  = directory{};
  auto const path = dir.path();
  REQUIRE(store::record_use(path, identity, "1.0").has_value());
  auto* raw = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(path.c_str(), &raw) == SQLITE_OK);
  // A migration still to run, which fails: as a process killed in the middle of one that a later version adds.
  REQUIRE(sqlite3_exec(raw, "delete from _centurion_migrations where version = (select max(version) from _centurion_migrations)",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(raw);
  auto const other = store::record_use(path, "another database", "2.0");
  REQUIRE_FALSE(other.has_value());
  CHECK_FALSE(store::recorded(path, "2.0"));
  CHECK_FALSE(store::record_use(path, identity, "2.0").has_value());
  CHECK(store::recorded(path, "2.0"));
}
