// The readers of `centurion annotate`: `show`, `add` and `history` read Centurion's store and nothing else
// of the run's record. A store written under the test's feet stands for the host's: no run is started, no daemon runs and the
// engine's database is never created. A reader opens the store without migrating it, so a store that is behind reads as empty
// and one that is ahead is `version_skew`, and neither is changed. `history --json` is the contract `centurion.spec.v1`.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store.sqlite;
import centurion.host;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Sets or clears an environment variable for one test and restores what was there.
class environment {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  environment(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    set(value);
  }
  environment(environment const&)                    = delete;
  auto operator=(environment const&) -> environment& = delete;
  ~environment() {
    set(_previous);
  }

private:
  void set(std::optional<std::string> const& value) const {
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// A directory with the command tree over an engine database in it that is never created, and drafts kept inside it.
class bench {
  fs::path                                     _root;
  environment                                  _no_store{"CENTURION_STORE", std::nullopt};
  environment                                  _drafts{"CENTURION_ANNOTATIONS", std::nullopt};
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  bench() {
    auto pattern = (fs::temp_directory_path() / "cd-annotate-store-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root     = fs::canonical(pattern);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    _options  = centurion::host::runtime_options(_root / "centurion.db", _registry);
    ::setenv("CENTURION_ANNOTATIONS", (_root / "drafts").c_str(), 1);
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto engine_database() const -> fs::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto store_path() const -> fs::path {
    return _root / "centurion-store.db";
  }
  [[nodiscard]] auto drafts_file(std::string_view run) const -> fs::path {
    return _root / "drafts" / std::format("{}.json", run);
  }

  /// Runs the command tree over @p database, which no command creates.
  [[nodiscard]] auto cli_over(std::string database, std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", std::move(database)});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(_options, centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    return cli_over(engine_database().string(), std::move(words));
  }
};

auto file_bytes(fs::path const& path) -> std::string {
  std::ifstream in{path, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

auto parse(std::string const& text) -> json::document {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto string_at(json::document const& document, std::string_view pointer) -> std::string {
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  INFO(pointer);
  REQUIRE(found.has_value());
  return *found;
}

auto number_at(json::document const& document, std::string_view pointer) -> std::int64_t {
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::int64_t>(); });
  INFO(pointer);
  REQUIRE(found.has_value());
  return *found;
}

auto absent(json::document const& document, std::string_view pointer) -> bool {
  return !document.root().at_pointer(pointer).has_value();
}

constexpr std::string_view first_text  = "# Spec\nline two\nline three\nline four\n";
constexpr std::string_view second_text = "# Spec\nline two, better\nline three\nline four\n";

auto blob_of(char digit) -> std::string {
  return std::string(40, digit);
}

auto version_of(std::string_view text, char digit) -> store::spec_version_record {
  return store::spec_version_record{.path_       = "docs/spec.md",
                                    .blob_       = blob_of(digit),
                                    .bytes_      = static_cast<std::int64_t>(text.size()),
                                    .line_count_ = store::count_lines(text),
                                    .text_       = std::string{text}};
}

/// A batch of three comments on the first version, for the gate @p gate_key that @p conductor opened: a replace, a delete and a
/// remark.
auto batch_for(std::string_view conductor, std::string_view gate_key = "phase-0.gate-1") -> store::spec_batch {
  auto batch = store::spec_batch{.batch_id_    = {},
                                 .gate_run_id_ = std::string{conductor},
                                 .gate_key_    = std::string{gate_key},
                                 .spec_path_   = "docs/spec.md",
                                 .blob_        = blob_of('a'),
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

/// Records the gate a batch answers, as `wf.gate` does before it asks.
void record_gate(store::database& writer, std::string_view run, store::spec_batch const& batch) {
  REQUIRE(
      store::put_gate(writer, run, batch.gate_run_id_, batch.gate_key_,
                      store::gate{.name_ = "spec", .summary_ = "Review the spec", .answers_ = {"approve", "reject", "revise"}})
          .has_value());
}

/// What the host's store holds after a run's spec gate was revised once: version 1, a batch of three comments and version 2,
/// which answers them. Returns the batch's identifier.
auto record_round(bench const& space, std::string_view run, std::string_view conductor) -> std::string {
  auto writer = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(writer.has_value());
  REQUIRE(store::put_spec_version(*writer, run, conductor, 1, version_of(first_text, 'a'), std::nullopt).has_value());
  auto const batch = batch_for(conductor);
  record_gate(*writer, run, batch);
  REQUIRE(store::put_spec_batch(*writer, run, conductor, batch).has_value());
  auto answered = store::spec_answered{.batch_id_ = batch.batch_id_, .answers_ = {}};
  answered.answers_.push_back({.comment_id_ = "c1", .verdict_ = "applied", .text_ = "Reworded."});
  answered.answers_.push_back({.comment_id_ = "c2", .verdict_ = "declined", .text_ = "The line stays."});
  answered.answers_.push_back({.comment_id_ = "c3", .verdict_ = "answered", .text_ = "Yes, it is."});
  REQUIRE(store::put_spec_version(*writer, run, conductor, 2, version_of(second_text, 'b'), answered).has_value());
  return batch.batch_id_;
}

/// A store as the binary that had every migration before the spec's left it.
void write_store_without_spec_tables(fs::path const& path) {
  auto files = std::vector<sqlite::migration_file>{};
  for (auto const& file : store::migration_files()) {
    if (!file.name_.starts_with("0008") && !file.name_.starts_with("0009") && !file.name_.starts_with("0010") &&
        !file.name_.starts_with("0011") && !file.name_.starts_with("0012") && !file.name_.starts_with("0013") &&
        !file.name_.starts_with("0014") && !file.name_.starts_with("0015") && !file.name_.starts_with("0016") &&
        !file.name_.starts_with("0017") && !file.name_.starts_with("0018") && !file.name_.starts_with("0019") &&
        !file.name_.starts_with("0020") && !file.name_.starts_with("0021")) {
      files.push_back(file);
    }
  }
  auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
  REQUIRE(set.has_value());
  auto opened = store::database::open(sqlite::options{.path_ = path});
  REQUIRE(opened.has_value());
  REQUIRE(set->run(*opened).has_value());
}

/// A store a later binary migrated: it has a version this binary does not know.
void write_store_from_the_future(fs::path const& path) {
  auto files = std::vector<sqlite::migration_file>{};
  for (auto const& file : store::migration_files()) {
    files.push_back(file);
  }
  files.push_back({.name_ = "0022_later.up.sql", .sql_ = "create table later (a integer);"});
  files.push_back({.name_ = "0022_later.down.sql", .sql_ = "drop table later;"});
  auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
  REQUIRE(set.has_value());
  auto opened = store::database::open(sqlite::options{.path_ = path});
  REQUIRE(opened.has_value());
  REQUIRE(set->run(*opened).has_value());
}

} // namespace

TEST_CASE("show and add read the store alone: no daemon, no run, no engine database", "[annotate][store-reader]") {
  auto const space = bench{};
  auto const id    = record_round(space, "root-1", "cond-a");
  static_cast<void>(id);

  auto const shown = space.cli({"annotate", "show", "root-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.starts_with("spec docs/spec.md  revision 2  blob " + blob_of('b') + "  4 lines\n"));
  CHECK(shown.out_.contains("2  line two, better\n"));
  CHECK(shown.err_.empty());

  auto const as_json = space.cli({"--json", "annotate", "show", "root-1"});
  REQUIRE(as_json.code_ == 0);
  auto const document = parse(as_json.out_);
  CHECK(number_at(document, "/revision") == 2);
  CHECK(string_at(document, "/conductor_run_id") == "cond-a");
  CHECK(string_at(document, "/blob") == blob_of('b'));
  CHECK(number_at(document, "/lines") == 4);
  CHECK(string_at(document, "/text") == second_text);

  // A draft is taken against the latest version in the store, and its quote is that version's text.
  auto const added = space.cli({"annotate", "add", "root-1", "--lines", "2", "--kind", "remark", "--text", "Why better?"});
  INFO(added.err_);
  REQUIRE(added.code_ == 0);
  auto const drafts = file_bytes(space.drafts_file("root-1"));
  CHECK(drafts.contains(blob_of('b')));
  CHECK(drafts.contains("line two, better"));
  CHECK(space.cli({"annotate", "add", "root-1", "--lines", "5", "--kind", "remark", "--text", "x"}).code_ == 2);

  CHECK_FALSE(fs::exists(space.engine_database()));
}

TEST_CASE("show works with only CENTURION_STORE set and an in-memory engine database", "[annotate][store-reader]") {
  auto const space = bench{};
  record_round(space, "root-1", "cond-a");

  auto const unset = space.cli_over(":memory:", {"annotate", "show", "root-1"});
  CHECK(unset.code_ == 1);
  CHECK(unset.err_.contains("no store is configured"));

  auto const set   = environment{"CENTURION_STORE", space.store_path().string()};
  auto const shown = space.cli_over(":memory:", {"annotate", "show", "root-1"});
  INFO(shown.err_);
  CHECK(shown.code_ == 0);
  CHECK(shown.out_.contains("revision 2"));
}

TEST_CASE("show and add of a run with no recorded version are no_version, and create nothing", "[annotate][store-reader]") {
  auto const space = bench{};

  SECTION("no store file") {
    auto const shown = space.cli({"annotate", "show", "root-1"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_.contains("no_version"));
    auto const added = space.cli({"annotate", "add", "root-1", "--lines", "1", "--kind", "remark", "--text", "x"});
    CHECK(added.code_ == 1);
    CHECK(added.err_.contains("no_version"));
    CHECK_FALSE(fs::exists(space.store_path()));
    CHECK_FALSE(fs::exists(space.drafts_file("root-1")));
  }
  SECTION("a store that holds another run") {
    record_round(space, "root-1", "cond-a");
    auto const shown = space.cli({"annotate", "show", "root-2"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_.contains("no_version"));
  }
  CHECK_FALSE(fs::exists(space.engine_database()));
}

TEST_CASE("a store that is behind reads as empty and is left as it is", "[annotate][store-reader]") {
  auto const space = bench{};
  write_store_without_spec_tables(space.store_path());
  auto const before = file_bytes(space.store_path());

  auto const shown = space.cli({"annotate", "show", "root-1"});
  CHECK(shown.code_ == 1);
  CHECK(shown.err_.contains("no_version"));
  auto const added = space.cli({"annotate", "add", "root-1", "--lines", "1", "--kind", "remark", "--text", "x"});
  CHECK(added.code_ == 1);
  CHECK(added.err_.contains("no_version"));
  auto const history = space.cli({"--json", "annotate", "history", "root-1"});
  INFO(history.err_);
  CHECK(history.code_ == 0);
  CHECK(history.out_ == R"({"format":"centurion.spec.v1","run_id":"root-1","conductors":[]})"
                        "\n");

  // Nothing migrated it: the file, with its version table, is byte for byte what it was.
  CHECK(file_bytes(space.store_path()) == before);
  CHECK_FALSE(fs::exists(space.engine_database()));
}

TEST_CASE("a store from a later binary is version_skew for every reader, and is left as it is", "[annotate][store-reader]") {
  auto const space = bench{};
  write_store_from_the_future(space.store_path());
  auto const before = file_bytes(space.store_path());

  auto const shown = space.cli({"annotate", "show", "root-1"});
  CHECK(shown.code_ == 2);
  CHECK(shown.err_.contains("version_skew"));
  auto const added = space.cli({"annotate", "add", "root-1", "--lines", "1", "--kind", "remark", "--text", "x"});
  CHECK(added.code_ == 2);
  CHECK(added.err_.contains("version_skew"));
  auto const history = space.cli({"--json", "annotate", "history", "root-1"});
  CHECK(history.code_ == 2);
  CHECK(history.out_.empty());
  CHECK(history.err_.contains("version_skew"));
  CHECK(file_bytes(space.store_path()) == before);
}

TEST_CASE("two conductors under one root: a reader names one, and history lists both", "[annotate][store-reader]") {
  auto const space = bench{};
  record_round(space, "root-1", "cond-b");
  record_round(space, "root-1", "cond-a");

  auto const ambiguous = space.cli({"annotate", "show", "root-1"});
  CHECK(ambiguous.code_ == 1);
  CHECK(ambiguous.err_.contains("ambiguous_conductor"));
  CHECK(ambiguous.err_.contains("cond-a"));
  CHECK(ambiguous.err_.contains("cond-b"));
  auto const refused = space.cli({"annotate", "add", "root-1", "--lines", "1", "--kind", "remark", "--text", "x"});
  CHECK(refused.code_ == 1);
  CHECK(refused.err_.contains("ambiguous_conductor"));
  CHECK_FALSE(fs::exists(space.drafts_file("root-1")));

  auto const named = space.cli({"--json", "annotate", "show", "root-1", "--conductor", "cond-b"});
  INFO(named.err_);
  REQUIRE(named.code_ == 0);
  CHECK(string_at(parse(named.out_), "/conductor_run_id") == "cond-b");
  CHECK(space.cli({"annotate", "add", "root-1", "--conductor", "cond-a", "--lines", "1", "--kind", "remark", "--text", "x"})
            .code_ == 0);
  CHECK(space.cli({"annotate", "show", "root-1", "--conductor", "cond-c"}).code_ == 1);

  auto const history = space.cli({"--json", "annotate", "history", "root-1"});
  REQUIRE(history.code_ == 0);
  auto const document = parse(history.out_);
  CHECK(string_at(document, "/conductors/0/conductor_run_id") == "cond-a");
  CHECK(string_at(document, "/conductors/1/conductor_run_id") == "cond-b");
  CHECK(string_at(document, "/conductors/0/batches/0/gate_run_id") == "cond-a");
  CHECK(string_at(document, "/conductors/0/batches/0/gate_key") == "phase-0.gate-1");
  CHECK(string_at(document, "/conductors/1/batches/0/gate_run_id") == "cond-b");
  CHECK(string_at(document, "/conductors/1/batches/0/gate_key") == "phase-0.gate-1");
  CHECK(number_at(document, "/conductors/1/versions/1/revision") == 2);
}

TEST_CASE("history --json is the centurion.spec.v1 contract", "[annotate][store-reader]") {
  auto const space = bench{};
  auto const id    = record_round(space, "root-1", "cond-a");

  // The times are the store's; everything else is fixed by the contract.
  auto reader = store::open_reader(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto record = store::spec_history((*reader)->connection_, "root-1");
  REQUIRE(record.has_value());
  REQUIRE(record->conductors_.size() == 1);
  auto const& held = record->conductors_.front();
  REQUIRE(held.versions_.size() == 2);
  REQUIRE(held.batches_.size() == 1);

  auto expected = std::string{
      R"({"format":"centurion.spec.v1","run_id":"root-1","conductors":[{"conductor_run_id":"cond-a","versions":[)"
      R"({"revision":1,"path":"docs/spec.md","blob":"@A@","bytes":@N1@,"lines":4,"text":"# Spec\nline two\nline three\nline four\n","recorded_at_ms":@T1@},)"
      R"({"revision":2,"path":"docs/spec.md","blob":"@B@","bytes":@N2@,"lines":4,"text":"# Spec\nline two, better\nline three\nline four\n","batch_id":"@ID@","recorded_at_ms":@T2@}],)"
      R"("batches":[{"batch_id":"@ID@","gate_run_id":"cond-a","gate_key":"phase-0.gate-1","spec_path":"docs/spec.md","blob":"@A@","actor_kind":"person","by_claimed":"alice","sent_at_ms":@SENT@,"comments":[)"
      R"({"id":"c1","kind":"replace","lines":{"start":2,"end":3},"quote":"line two\nline three","requirement_id":"R12","text":"Say it better.","replacement":"better two\nbetter three","answer":{"verdict":"applied","text":"Reworded.","revision":2}},)"
      R"({"id":"c2","kind":"delete","lines":{"start":4,"end":4},"quote":"line four","text":"","answer":{"verdict":"declined","text":"The line stays.","revision":2}},)"
      R"({"id":"c3","kind":"remark","lines":{"start":1,"end":1},"quote":"# Spec","text":"Is this the title?","answer":{"verdict":"answered","text":"Yes, it is.","revision":2}}]}]}]})"
      "\n"};
  auto const fill = [&](std::string_view token, std::string const& value) {
    for (auto at = expected.find(token); at != std::string::npos; at = expected.find(token)) {
      expected.replace(at, token.size(), value);
    }
  };
  fill("@A@", blob_of('a'));
  fill("@B@", blob_of('b'));
  fill("@ID@", id);
  fill("@N1@", std::to_string(first_text.size()));
  fill("@N2@", std::to_string(second_text.size()));
  fill("@T1@", std::to_string(held.versions_[0].recorded_at_ms_));
  fill("@T2@", std::to_string(held.versions_[1].recorded_at_ms_));
  fill("@SENT@", std::to_string(held.batches_[0].sent_at_ms_));

  auto const history = space.cli({"--json", "annotate", "history", "root-1"});
  INFO(history.err_);
  REQUIRE(history.code_ == 0);
  CHECK(history.out_ == expected);
  CHECK(history.err_.empty());
  // The optional members are absent when empty, and nothing is added.
  auto const document = parse(history.out_);
  CHECK(absent(document, "/conductors/0/versions/0/batch_id"));
  CHECK(absent(document, "/conductors/0/batches/0/comments/1/requirement_id"));
  CHECK(absent(document, "/conductors/0/batches/0/comments/1/replacement"));
  CHECK(absent(document, "/conductors/0/batches/0/comments/2/replacement"));
  CHECK(number_at(document, "/conductors/0/batches/0/comments/0/answer/revision") == 2);

  CHECK_FALSE(fs::exists(space.engine_database()));
}

TEST_CASE("history of an answered batch in text, and of a batch not answered yet", "[annotate][store-reader]") {
  auto const space = bench{};
  record_round(space, "root-1", "cond-a");
  {
    auto writer = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
    REQUIRE(writer.has_value());
    auto later  = batch_for("cond-a", "phase-0.gate-2");
    later.blob_ = blob_of('b');
    later.comments_.resize(1);
    later.by_claimed_ = "bob";
    later.batch_id_   = store::batch_id(later);
    record_gate(*writer, "root-1", later);
    REQUIRE(store::put_spec_batch(*writer, "root-1", "cond-a", later).has_value());
  }
  auto const shown = space.cli({"annotate", "history", "root-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.starts_with("spec record of run root-1\nconductor cond-a\n"));
  CHECK(shown.out_.contains("version 1  docs/spec.md  blob " + blob_of('a')));
  CHECK(shown.out_.contains("answers batch "));
  CHECK(shown.out_.contains("3 comments  by alice (person)  gate phase-0.gate-1"));
  CHECK(shown.out_.contains("1 comments  by bob (person)  gate phase-0.gate-2"));
  CHECK(shown.out_.contains("revision 2: applied  Reworded."));
  CHECK(shown.out_.contains("revision 2: declined  The line stays."));

  auto const none = space.cli({"annotate", "history", "root-2"});
  CHECK(none.code_ == 0);
  CHECK(none.out_ == "no spec data recorded for run root-2\n");
}

TEST_CASE("history says no store is configured with exit 1 and nothing else does", "[annotate][store-reader]") {
  auto const space = bench{};

  auto const unset = space.cli_over(":memory:", {"--json", "annotate", "history", "root-1"});
  CHECK(unset.code_ == 1);
  CHECK(unset.out_.empty());
  CHECK(unset.err_.contains("no store is configured"));

  // A store that is not there, or is empty, holds nothing: exit 0 with empty lists.
  auto const missing = space.cli({"--json", "annotate", "history", "root-1"});
  CHECK(missing.code_ == 0);
  CHECK(missing.out_ == R"({"format":"centurion.spec.v1","run_id":"root-1","conductors":[]})"
                        "\n");
  CHECK_FALSE(fs::exists(space.store_path()));
  {
    auto writer = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
    REQUIRE(writer.has_value());
  }
  auto const empty = space.cli({"--json", "annotate", "history", "root-1"});
  CHECK(empty.code_ == 0);
  CHECK(empty.out_ == missing.out_);

  // A file that is not a store at all is neither "not configured" nor empty.
  auto const broken = space.store_path().parent_path() / "broken.db";
  {
    std::ofstream{broken} << "this is not a database, and it is long enough to be read as one by sqlite" << std::string(200, 'x');
  }
  auto const set    = environment{"CENTURION_STORE", broken.string()};
  auto const failed = space.cli({"--json", "annotate", "history", "root-1"});
  CHECK(failed.code_ == 2);
  CHECK(failed.out_.empty());
}

TEST_CASE("terminal output of history and show escapes the hostile text a store holds", "[annotate][store-reader]") {
  auto const space = bench{};
  {
    auto writer = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
    REQUIRE(writer.has_value());
    auto const hostile = std::string{"\x1b[31mred\x1b[0m\x07"};
    REQUIRE(store::put_spec_version(*writer, "root-1", "cond-a", 1, version_of("# Spec\n", 'a'), std::nullopt).has_value());
    REQUIRE(sqlite::execute_sql(writer->native_handle(),
                                "update spec_versions set text = '" + hostile + "', bytes = " + std::to_string(hostile.size()) +
                                    ", line_count = 1",
                                "test")
                .has_value());
  }
  auto const clean = [](std::string const& text) { return !text.contains('\x1b') && !text.contains('\x07'); };
  auto const shown = space.cli({"annotate", "show", "root-1"});
  INFO(shown.out_ << shown.err_);
  CHECK(clean(shown.out_));
  CHECK(clean(shown.err_));
  auto const history = space.cli({"annotate", "history", "root-1"});
  CHECK(clean(history.out_));
  CHECK(clean(history.err_));
}

TEST_CASE("no spec reader of the command tree reads the engine's effect log, a child's input or an answer's text",
          "[annotate][rules]") {
  auto const here = fs::path{std::source_location::current().file_name()}.parent_path();
  REQUIRE(fs::is_directory(here));
  auto inspected = 0;
  for (auto const& entry : fs::directory_iterator{here}) {
    auto const name = entry.path().filename().string();
    if (!entry.is_regular_file() || name.ends_with(".t.cpp") || !(name.ends_with(".cpp") || name.ends_with(".cppm"))) {
      continue;
    }
    // `recording export` is not a spec reader: it reads the effect log's `turn.call` rows by design.
    if (name == "recording_export.cpp") {
      continue;
    }
    ++inspected;
    INFO(name);
    auto const text = file_bytes(entry.path());
    CHECK_FALSE(text.contains("effects("));
    CHECK_FALSE(text.contains("run.effects"));
    CHECK_FALSE(text.contains("capability_calls"));
    if (name == "annotate.cpp") {
      CHECK_FALSE(text.contains("store.document"));
      CHECK_FALSE(text.contains("capture"));
      CHECK_FALSE(text.contains("read_recorded"));
      // The fate of a send comes from the store's rows (the gate's recorded outcome). The command never reads what an engine
      // answer said: not the interaction's response, and not an interaction by id.
      CHECK_FALSE(text.contains("response_json_"));
      CHECK_FALSE(text.contains("interactions()"));
      CHECK_FALSE(text.contains("runtime::open"));
    }
  }
  CHECK(inspected >= 5);
}
