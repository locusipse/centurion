// `centurion pr show`, `centurion review show` and `centurion request show`: they read a delivery
// run's pull request, reviews, decisions and request from Centurion's store alone, in text and as the
// `centurion.pull_request.v1`, `centurion.review.v1` and `centurion.delivery_request.v1` JSON, and refuse to choose between
// several conductor runs under one root.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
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

/// A directory with the command tree over an engine database in it that is never created: `pr show` and `review show` must not
/// need it.
class bench {
  fs::path                                     _root;
  environment                                  _no_store{"CENTURION_STORE", std::nullopt};
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  bench() {
    auto pattern = (fs::temp_directory_path() / "cd-show-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root     = fs::canonical(pattern);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    _options  = centurion::host::runtime_options(_root / "centurion.db", _registry);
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

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", engine_database().string()});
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
};

auto sample_pull_request(std::string_view title = "Add two files") -> store::pull_request {
  return store::pull_request{.verdict_ = "done",
                             .reason_  = "every acceptance check passed and no finding blocks",
                             .title_   = std::string{title},
                             .body_    = "## Summary\nAdd two files.\n\n## Files changed\n- one.txt\n",
                             .branch_  = "feat/chain",
                             .head_    = std::string(40, 'c')};
}

auto sample_finding() -> store::review_finding {
  return store::review_finding{.severity_ = "blocking",
                               .scope_    = "build",
                               .title_    = "The file is wrong",
                               .detail_   = "Line one.\nLine two.",
                               .path_     = "one.txt",
                               .line_     = 12,
                               .lens_     = "correctness"};
}

auto sample_review(std::string_view summary = "One finding.") -> store::review {
  return store::review{.actor_         = "centurion-delivery-review@1",
                       .summary_       = std::string{summary},
                       .lenses_        = {"correctness", "risk"},
                       .truncated_     = false,
                       .files_changed_ = 2,
                       .findings_      = {sample_finding()}};
}

auto sample_decision(std::string_view action = "rework_build") -> store::decision {
  auto value = store::decision{
      .action_     = std::string{action},
      .reason_     = "an acceptance check failed: files-exist",
      .blocking_   = 1,
      .acceptance_ = {{"files-exist", false}},
      .steps_      = {{"one", true, std::string(40, 'd'), std::nullopt}, {"two", false, std::nullopt, "checks_failed"}},
      .rework_     = std::nullopt};
  if (action == "rework_build") {
    value.rework_ = store::rework{.summary_ = "One check failed.", .findings_ = {sample_finding()}};
  }
  return value;
}

/// Records a pull request, a review and a decision of round @p round under @p run, written by @p writer.
void record(bench const& space, std::string_view run, std::string_view writer, std::int64_t round = 1,
            std::string_view title = "Add two files") {
  auto opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(opened.has_value());
  REQUIRE(store::put_pull_request(*opened, run, writer, sample_pull_request(title)).has_value());
  REQUIRE(store::put_review(*opened, run, writer, round, sample_review()).has_value());
  REQUIRE(store::put_decision(*opened, run, writer, round, sample_decision()).has_value());
}

auto sample_request() -> store::delivery_request {
  return store::delivery_request{.prompt_             = "Add two files.\nKeep them small.",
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

/// Records a delivery request under @p run, written by @p writer.
void record_request(bench const& space, std::string_view run, std::string_view writer) {
  auto opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(opened.has_value());
  REQUIRE(store::put_delivery_request(*opened, run, writer, sample_request()).has_value());
}

auto parse(std::string const& text) -> json::document {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto string_at(json::document const& document, std::string_view pointer) -> std::string {
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto number_at(json::document const& document, std::string_view pointer) -> std::int64_t {
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::int64_t>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto flag_at(json::document const& document, std::string_view pointer) -> bool {
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<bool>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto is_null(json::document const& document, std::string_view pointer) -> bool {
  auto found = document.root().at_pointer(pointer);
  REQUIRE(found.has_value());
  return found->type() == json::value_type::null;
}

} // namespace

TEST_CASE("pr show prints the recorded pull request text", "[pr][cli]") {
  auto const space = bench{};
  record(space, "run-1", "writer-run");

  auto const shown = space.cli({"pr", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.starts_with("Pull request of run run-1, recorded "));
  CHECK(shown.out_.contains("by run writer-run"));
  CHECK(shown.out_.contains("verdict done  branch feat/chain  head " + std::string(40, 'c')));
  CHECK(shown.out_.contains("reason: every acceptance check passed and no finding blocks"));
  CHECK(shown.out_.contains("Title: Add two files"));
  CHECK(shown.out_.contains("## Summary\nAdd two files.\n"));
  CHECK(shown.err_.empty());
}

TEST_CASE("pr show --json is the centurion.pull_request.v1 contract", "[pr][cli]") {
  auto const space = bench{};
  record(space, "run-1", "writer-run");

  auto const shown = space.cli({"--json", "pr", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  REQUIRE(shown.out_.ends_with("\n"));
  auto const document = parse(shown.out_);
  CHECK(string_at(document, "/format") == "centurion.pull_request.v1");
  CHECK(string_at(document, "/run_id") == "run-1");
  CHECK(string_at(document, "/writer_run_id") == "writer-run");
  CHECK(string_at(document, "/verdict") == "done");
  CHECK(string_at(document, "/reason") == "every acceptance check passed and no finding blocks");
  CHECK(string_at(document, "/title") == "Add two files");
  CHECK(string_at(document, "/body") == sample_pull_request().body_);
  CHECK(string_at(document, "/branch") == "feat/chain");
  CHECK(string_at(document, "/head") == std::string(40, 'c'));
  CHECK(string_at(document, "/sha256") == store::digest(sample_pull_request()));
  CHECK(number_at(document, "/recorded_at_ms") > 0);
  // The keys are the contract.
  CHECK(shown.out_.starts_with(
      R"({"format":"centurion.pull_request.v1","run_id":"run-1","writer_run_id":"writer-run","verdict":"done","reason":)"));
}

TEST_CASE("pr show says what is missing, and needs no engine file", "[pr][cli]") {
  auto const space = bench{};
  SECTION("no store file") {
    auto const shown = space.cli({"pr", "show", "run-1"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_ == "error: no pull request recorded for run-1\n");
    CHECK_FALSE(fs::exists(space.store_path()));
    CHECK_FALSE(fs::exists(space.engine_database()));
  }
  SECTION("another run, another writer") {
    record(space, "run-1", "writer-run");
    CHECK(space.cli({"pr", "show", "run-2"}).code_ == 1);
    auto const other = space.cli({"pr", "show", "run-1", "--writer", "nobody"});
    CHECK(other.code_ == 1);
    CHECK(other.err_ == "error: no pull request recorded for run-1\n");
    CHECK(space.cli({"pr", "show", "run-1", "--writer", ""}).code_ == 2);
    CHECK_FALSE(fs::exists(space.engine_database()));
  }
}

TEST_CASE("pr show lists the writers when a root has more than one, and --writer chooses", "[pr][cli]") {
  auto const space = bench{};
  record(space, "run-1", "writer-a", 1, "First");
  record(space, "run-1", "writer-b", 1, "Second");

  auto const ambiguous = space.cli({"pr", "show", "run-1"});
  CHECK(ambiguous.code_ == 2);
  CHECK(ambiguous.out_.empty());
  CHECK(ambiguous.err_.contains("writer-a, writer-b"));
  CHECK(ambiguous.err_.contains("--writer"));

  auto const chosen = space.cli({"--json", "pr", "show", "run-1", "--writer", "writer-b"});
  REQUIRE(chosen.code_ == 0);
  CHECK(string_at(parse(chosen.out_), "/title") == "Second");
}

TEST_CASE("request show prints what the run was asked to do", "[request][cli]") {
  auto const space = bench{};
  record_request(space, "run-1", "writer-run");

  auto const shown = space.cli({"request", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.starts_with("Delivery request of run run-1, recorded "));
  CHECK(shown.out_.contains("by run writer-run"));
  CHECK(shown.out_.contains("branch feat/chain  specification docs/spec.md  shape baseline"));
  CHECK(
      shown.out_.contains("rounds 2  fix rounds 1  spec revisions 3  attempts 4096  budget 2.500000 USD  per call 0.500000 USD"));
  CHECK(shown.out_.contains("review lenses correctness, risk  a major finding blocks"));
  CHECK(shown.out_.contains("Task:\nAdd two files.\nKeep them small.\n"));
  CHECK(shown.err_.empty());
}

TEST_CASE("request show --json is the centurion.delivery_request.v1 contract", "[request][cli]") {
  auto const space = bench{};
  record_request(space, "run-1", "writer-run");

  auto const shown = space.cli({"--json", "request", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  REQUIRE(shown.out_.ends_with("\n"));
  auto const document = parse(shown.out_);
  CHECK(string_at(document, "/format") == "centurion.delivery_request.v1");
  CHECK(string_at(document, "/run_id") == "run-1");
  CHECK(string_at(document, "/writer_run_id") == "writer-run");
  CHECK(string_at(document, "/prompt") == "Add two files.\nKeep them small.");
  CHECK(string_at(document, "/spec_path") == "docs/spec.md");
  CHECK(string_at(document, "/branch") == "feat/chain");
  CHECK(string_at(document, "/shape_name") == "baseline");
  CHECK(number_at(document, "/max_rounds") == 2);
  CHECK(number_at(document, "/fix_rounds") == 1);
  CHECK(number_at(document, "/max_revisions") == 3);
  CHECK(number_at(document, "/attempt_budget") == 4096);
  CHECK(number_at(document, "/budget_micro_usd") == 2'500'000);
  CHECK(number_at(document, "/max_call_micro_usd") == 500'000);
  CHECK(string_at(document, "/lenses/1") == "risk");
  CHECK(flag_at(document, "/block_on_major"));
  CHECK(string_at(document, "/sha256") == store::digest(sample_request()));
  CHECK(number_at(document, "/recorded_at_ms") > 0);
  CHECK(shown.out_.starts_with(
      R"({"format":"centurion.delivery_request.v1","run_id":"run-1","writer_run_id":"writer-run","prompt":)"));
}

TEST_CASE("request show reads a run that has nothing else recorded, says what is missing and needs no engine file",
          "[request][cli]") {
  auto const space = bench{};
  SECTION("no store file") {
    auto const shown = space.cli({"request", "show", "run-1"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_ == "error: no delivery request recorded for run-1\n");
    CHECK_FALSE(fs::exists(space.store_path()));
    CHECK_FALSE(fs::exists(space.engine_database()));
  }
  SECTION("the request alone is shown while pr show has nothing") {
    record_request(space, "run-1", "writer-run");
    CHECK(space.cli({"request", "show", "run-1"}).code_ == 0);
    CHECK(space.cli({"pr", "show", "run-1"}).code_ == 1);
    CHECK(space.cli({"request", "show", "run-2"}).code_ == 1);
    CHECK(space.cli({"request", "show", "run-1", "--writer", "nobody"}).code_ == 1);
    CHECK(space.cli({"request", "show", "run-1", "--writer", ""}).code_ == 2);
    CHECK_FALSE(fs::exists(space.engine_database()));
  }
  SECTION("two conductor runs under one root are listed, and --writer chooses") {
    record_request(space, "run-1", "writer-a");
    record_request(space, "run-1", "writer-b");
    auto const ambiguous = space.cli({"request", "show", "run-1"});
    CHECK(ambiguous.code_ == 2);
    CHECK(ambiguous.err_.contains("writer-a, writer-b"));
    CHECK(space.cli({"request", "show", "run-1", "--writer", "writer-b"}).code_ == 0);
  }
}

TEST_CASE("review show prints each round's review, findings and decision", "[review][cli]") {
  auto const space = bench{};
  record(space, "run-1", "writer-run", 1);
  record(space, "run-1", "writer-run", 2);

  auto const shown = space.cli({"review", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.starts_with("Reviews and decisions of run run-1 by run writer-run\n"));
  CHECK(shown.out_.contains("\nRound 1\n"));
  CHECK(shown.out_.contains("\nRound 2\n"));
  CHECK(shown.out_.contains("Review by centurion-delivery-review@1"));
  CHECK(shown.out_.contains("lenses: correctness, risk  files changed: 2"));
  CHECK(shown.out_.contains("[blocking build correctness one.txt:12] The file is wrong"));
  CHECK(shown.out_.contains("      Line one.\n      Line two.\n"));
  CHECK(shown.out_.contains("Decision: rework_build"));
  CHECK(shown.out_.contains("acceptance files-exist: FAILED"));
  CHECK(shown.out_.contains("step one: passed, commit " + std::string(40, 'd')));
  CHECK(shown.out_.contains("step two: FAILED, failure checks_failed"));
  CHECK(shown.out_.contains("sent back:"));

  auto const second = space.cli({"review", "show", "run-1", "--round", "2"});
  REQUIRE(second.code_ == 0);
  CHECK(second.out_.contains("Round 2"));
  CHECK_FALSE(second.out_.contains("Round 1"));
}

TEST_CASE("review show --json is the centurion.review.v1 contract", "[review][cli]") {
  auto const space = bench{};
  record(space, "run-1", "writer-run", 1);
  {
    // A round with only a decision (an escalation before the review) and no review.
    auto opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
    REQUIRE(opened.has_value());
    auto escalation        = sample_decision("escalate");
    escalation.acceptance_ = {};
    escalation.steps_      = {};
    escalation.blocking_   = 0;
    REQUIRE(store::put_decision(*opened, "run-1", "writer-run", 2, escalation).has_value());
  }

  auto const shown = space.cli({"--json", "review", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  REQUIRE(shown.out_.ends_with("\n"));
  auto const document = parse(shown.out_);
  CHECK(string_at(document, "/format") == "centurion.review.v1");
  CHECK(string_at(document, "/root_run_id") == "run-1");
  CHECK(string_at(document, "/writer_run_id") == "writer-run");
  CHECK(number_at(document, "/rounds/0/round") == 1);
  CHECK(string_at(document, "/rounds/0/review/actor") == "centurion-delivery-review@1");
  CHECK(string_at(document, "/rounds/0/review/summary") == "One finding.");
  CHECK(string_at(document, "/rounds/0/review/lenses/1") == "risk");
  CHECK_FALSE(flag_at(document, "/rounds/0/review/truncated"));
  CHECK(number_at(document, "/rounds/0/review/files_changed") == 2);
  CHECK(string_at(document, "/rounds/0/review/findings/0/severity") == "blocking");
  CHECK(string_at(document, "/rounds/0/review/findings/0/scope") == "build");
  CHECK(string_at(document, "/rounds/0/review/findings/0/title") == "The file is wrong");
  CHECK(string_at(document, "/rounds/0/review/findings/0/detail") == "Line one.\nLine two.");
  CHECK(string_at(document, "/rounds/0/review/findings/0/path") == "one.txt");
  CHECK(number_at(document, "/rounds/0/review/findings/0/line") == 12);
  CHECK(string_at(document, "/rounds/0/review/findings/0/lens") == "correctness");
  CHECK(string_at(document, "/rounds/0/review/sha256") == store::digest(sample_review()));
  CHECK(string_at(document, "/rounds/0/decision/action") == "rework_build");
  CHECK(number_at(document, "/rounds/0/decision/blocking") == 1);
  CHECK(string_at(document, "/rounds/0/decision/acceptance/0/name") == "files-exist");
  CHECK_FALSE(flag_at(document, "/rounds/0/decision/acceptance/0/passed"));
  CHECK(string_at(document, "/rounds/0/decision/steps/0/id") == "one");
  CHECK(string_at(document, "/rounds/0/decision/steps/0/commit") == std::string(40, 'd'));
  CHECK(is_null(document, "/rounds/0/decision/steps/0/failure"));
  CHECK(is_null(document, "/rounds/0/decision/steps/1/commit"));
  CHECK(string_at(document, "/rounds/0/decision/steps/1/failure") == "checks_failed");
  CHECK(string_at(document, "/rounds/0/decision/rework/summary") == "One check failed.");
  CHECK(string_at(document, "/rounds/0/decision/rework/findings/0/title") == "The file is wrong");
  CHECK(document.root().at_pointer("/rounds/0/decision/rework/findings/0/lens").has_value() == false);
  CHECK(string_at(document, "/rounds/0/decision/sha256") == store::digest(sample_decision()));
  // Round 2 has a decision and no review.
  CHECK(number_at(document, "/rounds/1/round") == 2);
  CHECK(is_null(document, "/rounds/1/review"));
  CHECK(string_at(document, "/rounds/1/decision/action") == "escalate");
  CHECK(is_null(document, "/rounds/1/decision/rework"));
  CHECK(document.root().at_pointer("/rounds/2").has_value() == false);
  CHECK(shown.out_.starts_with(
      R"({"format":"centurion.review.v1","root_run_id":"run-1","writer_run_id":"writer-run","rounds":[{"round":1,"review":{"actor":)"));
}

TEST_CASE("review show says what is missing, and refuses a bad option", "[review][cli]") {
  auto const space = bench{};
  SECTION("no store file") {
    auto const shown = space.cli({"review", "show", "run-1"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_ == "error: no review or decision recorded for run-1\n");
    CHECK_FALSE(fs::exists(space.store_path()));
    CHECK_FALSE(fs::exists(space.engine_database()));
  }
  SECTION("a round that is not there, a run that is not there") {
    record(space, "run-1", "writer-run");
    auto const round = space.cli({"review", "show", "run-1", "--round", "3"});
    CHECK(round.code_ == 1);
    CHECK(round.err_ == "error: no review or decision recorded for run-1 at round 3\n");
    CHECK(space.cli({"review", "show", "run-2"}).code_ == 1);
    CHECK(space.cli({"review", "show", "run-1", "--writer", "nobody"}).code_ == 1);
  }
  SECTION("a round is a whole number from 1 to 99") {
    // The bounds are the command's; a value that is no unsigned integer is a parse error before the command runs.
    for (auto const* bad : {"0", "100"}) {
      INFO(bad);
      auto const shown = space.cli({"review", "show", "run-1", "--round", bad});
      CHECK(shown.code_ == 2);
      CHECK(shown.err_ == "error: --round is a whole number from 1 to 99\n");
    }
    for (auto const* bad : {"-1", "x", "1.5", ""}) {
      INFO(bad);
      auto const shown = space.cli({"review", "show", "run-1", "--round", bad});
      CHECK(shown.code_ == 2);
      CHECK(shown.err_ == "error: invalid value for '--round'\n");
      CHECK(shown.out_.empty());
    }
    // A leading zero is a number like any other now: round 1.
    CHECK(space.cli({"review", "show", "run-1", "--round", "01"}).code_ == 1);
  }
}

TEST_CASE("review show lists the writers when a root has more than one, and --writer chooses", "[review][cli]") {
  auto const space = bench{};
  record(space, "run-1", "writer-a", 1);
  record(space, "run-1", "writer-b", 1);
  {
    auto opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
    REQUIRE(opened.has_value());
    REQUIRE(store::put_decision(*opened, "run-1", "writer-b", 2, sample_decision("done")).has_value());
  }

  auto const ambiguous = space.cli({"review", "show", "run-1"});
  CHECK(ambiguous.code_ == 2);
  CHECK(ambiguous.out_.empty());
  CHECK(ambiguous.err_.contains("writer-a, writer-b"));

  auto const chosen = space.cli({"--json", "review", "show", "run-1", "--writer", "writer-b"});
  REQUIRE(chosen.code_ == 0);
  auto const document = parse(chosen.out_);
  CHECK(string_at(document, "/writer_run_id") == "writer-b");
  CHECK(string_at(document, "/rounds/1/decision/action") == "done");
  auto const other = space.cli({"--json", "review", "show", "run-1", "--writer", "writer-a"});
  REQUIRE(other.code_ == 0);
  CHECK(parse(other.out_).root().at_pointer("/rounds/1").has_value() == false);
}

/// A store migrated with the scripts whose file names @p keep accepts, plus @p extra scripts of a later Centurion.
void migrate_with(bench const&                                            space, bool (*keep)(std::string_view),
                  std::vector<std::pair<std::string, std::string>> const& extra = {}) {
  auto scripts = std::vector<std::pair<std::string, std::string>>{};
  for (auto const& file : store::migration_files()) {
    if (keep(file.name_)) {
      scripts.emplace_back(std::string{file.name_}, std::string{file.sql_});
    }
  }
  scripts.insert(scripts.end(), extra.begin(), extra.end());
  auto files = std::vector<sqlite::migration_file>{};
  for (auto const& [name, sql] : scripts) {
    files.push_back({.name_ = name, .sql_ = sql});
  }
  auto migrator = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
  REQUIRE(migrator.has_value());
  auto opened = store::database::open(sqlite::options{.path_ = space.store_path()});
  REQUIRE(opened.has_value());
  REQUIRE(migrator->run(*opened).has_value());
}

TEST_CASE("pr show and review show read an older store as it is, and refuse a newer one", "[pr][review][cli]") {
  auto const space = bench{};
  SECTION("a store from before the delivery records has none, and stays as it is") {
    // The migrations up to the gates, the steering notes and the snapshots: the delivery records and the later ones (the
    // delivery request, the spec, the actors) are not there.
    migrate_with(space, [](std::string_view name) { return name < std::string_view{"0006_"}; });
    CHECK(space.cli({"pr", "show", "run-1"}).code_ == 1);
    CHECK(space.cli({"review", "show", "run-1"}).code_ == 1);
    CHECK(space.cli({"request", "show", "run-1"}).code_ == 1);
    auto opened = store::database::open(sqlite::options{.path_ = space.store_path()});
    REQUIRE(opened.has_value());
    auto query = sqlite::statement{};
    REQUIRE(
        query.prepare(opened->native_handle(), "select count(*) from sqlite_master where name = 'pull_requests'").has_value());
    REQUIRE(sqlite3_step(query.get()) == SQLITE_ROW);
    CHECK(sqlite3_column_int64(query.get(), 0) == 0);
  }
  SECTION("a store a newer Centurion wrote") {
    migrate_with(space, [](std::string_view) { return true; },
                 {{"0022_later.up.sql", "create table later (a integer);"}, {"0022_later.down.sql", "drop table later;"}});
    auto const pr = space.cli({"pr", "show", "run-1"});
    CHECK(pr.code_ == 2);
    CHECK(pr.err_.contains("newer centurion"));
    CHECK(space.cli({"review", "show", "run-1"}).code_ == 2);
    CHECK(space.cli({"request", "show", "run-1"}).code_ == 2);
  }
  SECTION("a store from before the delivery request has the pull request and no request") {
    migrate_with(space, [](std::string_view name) { return name < std::string_view{"0007_"}; });
    CHECK(space.cli({"request", "show", "run-1"}).code_ == 1);
    CHECK(space.cli({"pr", "show", "run-1"}).code_ == 1);
  }
}

// It shows that each command prints rows written through the store's present functions. It does not show that rows an
// earlier release wrote read the same.
TEST_CASE("a store that holds every record of a long run opens, and each command that reads it prints them",
          "[plan][pr][review][request][annotate][cli]") {
  auto const space = bench{};
  {
    auto opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
    REQUIRE(opened.has_value());
    auto const plan = store::plan{.summary_ = "Add two files.",
                                  .steps_   = {store::plan_step{.id_             = "one",
                                                                .title_          = "Add the first file",
                                                                .commit_message_ = "feat: the first file",
                                                                .paths_          = {"one.txt"},
                                                                .checks_         = {},
                                                                .instructions_   = "Write it."}}};
    REQUIRE(store::put_plan(*opened, "run-1", "run-1", 1, plan).has_value());

    // A spec version, a batch of comments on it at the gate that took them, and the version that answers the batch.
    auto const text    = std::string{"# Spec\nThe sky is teal.\n"};
    auto const version = [&](std::string const& body, char digit) {
      return store::spec_version_record{.path_       = "docs/spec.md",
                                        .blob_       = std::string(40, digit),
                                        .bytes_      = static_cast<std::int64_t>(body.size()),
                                        .line_count_ = store::count_lines(body),
                                        .text_       = body};
    };
    REQUIRE(store::put_spec_version(*opened, "run-1", "run-1", 1, version(text, 'a'), std::nullopt).has_value());
    auto batch = store::spec_batch{.batch_id_    = {},
                                   .gate_run_id_ = "run-1",
                                   .gate_key_    = "phase-0.gate-1",
                                   .spec_path_   = "docs/spec.md",
                                   .blob_        = std::string(40, 'a'),
                                   .actor_kind_  = "person",
                                   .by_claimed_  = "alice",
                                   .comments_    = {}};
    batch.comments_.push_back(store::spec_comment{.id_             = "c1",
                                                  .kind_           = "remark",
                                                  .first_line_     = 2,
                                                  .last_line_      = 2,
                                                  .quote_          = "The sky is teal.",
                                                  .requirement_id_ = std::nullopt,
                                                  .text_           = "Why teal?",
                                                  .replacement_    = std::nullopt});
    batch.batch_id_ = store::batch_id(batch);
    REQUIRE(
        store::put_gate(*opened, "run-1", "run-1", "phase-0.gate-1",
                        store::gate{.name_ = "spec", .summary_ = "Review the spec", .answers_ = {"approve", "reject", "revise"}})
            .has_value());
    REQUIRE(store::put_spec_batch(*opened, "run-1", "run-1", batch).has_value());
    auto const answered = store::spec_answered{
        .batch_id_ = batch.batch_id_, .answers_ = {{.comment_id_ = "c1", .verdict_ = "answered", .text_ = "It is the colour."}}};
    REQUIRE(store::put_spec_version(*opened, "run-1", "run-1", 2, version(text + "More.\n", 'b'), answered).has_value());
  }
  record_request(space, "run-1", "run-1");
  record(space, "run-1", "run-1");

  auto const shown = [&](std::vector<std::string> words) {
    auto const ran = space.cli(std::move(words));
    INFO(ran.err_);
    REQUIRE(ran.code_ == 0);
    return ran.out_;
  };
  CHECK(shown({"plan", "show", "run-1"}).contains("1. one  Add the first file"));
  CHECK(shown({"request", "show", "run-1"}).contains("Add two files.\nKeep them small."));
  auto const reviews = shown({"review", "show", "run-1"});
  CHECK(reviews.contains("[blocking build correctness one.txt:12] The file is wrong"));
  CHECK(reviews.contains("Decision: rework_build"));
  CHECK(shown({"pr", "show", "run-1"}).contains("Title: Add two files"));
  auto const history = shown({"annotate", "history", "run-1"});
  CHECK(history.contains("Why teal?"));
  CHECK(history.contains("It is the colour."));
  CHECK_FALSE(fs::exists(space.engine_database()));
}
