// `centurion gate list ROOT --recorded` (ADR-0094): the gates a root run recorded, read from Centurion's store alone. A store
// written under the test's feet stands for the host's: no run is started, no daemon runs and the engine's database is never
// created or opened. A reader opens the store without migrating it, so a store that is behind lists nothing and one that is
// ahead is `version_skew`, and neither is changed.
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

/// A directory with the command tree over an engine database in it that is never created.
class bench {
  fs::path                                     _root;
  environment                                  _no_store{"CENTURION_STORE", std::nullopt};
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  bench() {
    auto pattern = (fs::temp_directory_path() / "cd-gates-recorded-XXXXXX").string();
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

  /// Runs the command tree over @p database, which no command creates, with the store's location in the environment or not.
  [[nodiscard]] auto cli_over(std::string database, std::vector<std::string> words, bool store_set = true) const -> outcome {
    auto const where =
        environment{"CENTURION_STORE", store_set ? std::optional<std::string>{store_path().string()} : std::nullopt};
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

  [[nodiscard]] auto cli(std::vector<std::string> words, bool store_set = true) const -> outcome {
    return cli_over(engine_database().string(), std::move(words), store_set);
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

/// The JSON pointer of the gate named @p name in a listing. Gates opened in the same millisecond list in the order of their run
/// ids, so a test finds a gate by its name.
auto gate_named(json::document const& document, std::string_view name) -> std::string {
  for (auto index = 0; index < 8; ++index) {
    auto const pointer = std::format("/gates/{}", index);
    auto const found = document.root().at_pointer(pointer + "/name").and_then([](json::value v) { return v.get<std::string>(); });
    if (found && *found == name) {
      return pointer;
    }
  }
  FAIL("no gate named " << name);
  return {};
}

auto absent(json::document const& document, std::string_view pointer) -> bool {
  return !document.root().at_pointer(pointer).has_value();
}

/// What the host's store holds for a root run that opened two gates, one of them in a child run: the first is settled by an
/// answer attempt with a reason and a principal, and the second is still open.
void record_gates(bench const& space) {
  auto writer = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(writer.has_value());
  REQUIRE(store::put_gate(*writer, "root-1", "root-1", "phase-1.gate-1",
                          store::gate{.name_ = "plan", .summary_ = "Review the plan", .answers_ = {"approve", "reject"}})
              .has_value());
  REQUIRE(
      store::put_gate(*writer, "root-1", "child-1", "phase-1.gate-1",
                      store::gate{.name_ = "spec", .summary_ = "Review the spec", .answers_ = {"approve", "reject", "revise"}})
          .has_value());
  REQUIRE(store::put_gate_answer(*writer, "root-1", "root-1", "phase-1.gate-1",
                                 store::gate_answer{.answer_id_      = "a1",
                                                    .interaction_id_ = "i1",
                                                    .decision_       = "reject",
                                                    .reason_         = "Too wide.",
                                                    .by_principal_   = "alice"})
              .has_value());
  REQUIRE(store::put_gate_settlement(*writer, "root-1", "root-1", "phase-1.gate-1",
                                     store::gate_settlement{.answer_id_ = "a1", .decision_ = "reject"})
              .has_value());
}

/// A store as the binary that had only the first @p count migrations left it.
void write_store_with(fs::path const& path, std::size_t count) {
  auto files = std::vector<sqlite::migration_file>{};
  for (auto const& file : store::migration_files()) {
    if (std::stoul(std::string{file.name_.substr(0, 4)}) <= count) {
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
  files.push_back({.name_ = "0011_later.up.sql", .sql_ = "create table later (a integer);"});
  files.push_back({.name_ = "0011_later.down.sql", .sql_ = "drop table later;"});
  auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
  REQUIRE(set.has_value());
  auto opened = store::database::open(sqlite::options{.path_ = path});
  REQUIRE(opened.has_value());
  REQUIRE(set->run(*opened).has_value());
}

constexpr std::string_view empty_listing =
    R"({"format":"centurion.gates.v1","root_run_id":"root-1","gates":[],"other_interactions":[]})"
    "\n";

} // namespace

TEST_CASE("gate list --recorded lists a root's gates from the store with no engine database", "[gate][recorded]") {
  auto const space = bench{};
  record_gates(space);
  REQUIRE_FALSE(fs::exists(space.engine_database()));

  auto const listed = space.cli({"--json", "gate", "list", "root-1", "--recorded"});
  INFO(listed.err_);
  REQUIRE(listed.code_ == 0);
  CHECK(listed.err_.empty());
  auto const document = parse(listed.out_);
  CHECK(string_at(document, "/format") == "centurion.gates.v1");
  CHECK(string_at(document, "/root_run_id") == "root-1");
  // Both gates, one settled and one open, none with an interaction id.
  auto const plan = gate_named(document, "plan");
  auto const spec = gate_named(document, "spec");
  CHECK(string_at(document, plan + "/run_id") == "root-1");
  CHECK(string_at(document, plan + "/key") == "phase-1.gate-1");
  CHECK(string_at(document, plan + "/summary") == "Review the plan");
  CHECK(string_at(document, plan + "/answers/1") == "reject");
  CHECK(string_at(document, plan + "/status") == "settled");
  CHECK(string_at(document, plan + "/settlement/decision") == "reject");
  CHECK(string_at(document, plan + "/settlement/reason") == "Too wide.");
  CHECK(string_at(document, plan + "/settlement/by") == "alice");
  CHECK(string_at(document, spec + "/run_id") == "child-1");
  CHECK(string_at(document, spec + "/answers/2") == "revise");
  CHECK(string_at(document, spec + "/status") == "open");
  CHECK(absent(document, spec + "/settlement"));
  CHECK(absent(document, plan + "/interaction_id"));
  CHECK(absent(document, spec + "/interaction_id"));
  CHECK(absent(document, "/gates/2"));
  CHECK(absent(document, "/other_interactions/0"));

  auto const text = space.cli({"gate", "list", "root-1", "--recorded"});
  REQUIRE(text.code_ == 0);
  CHECK(text.out_.contains("-  run root-1  gate plan  settled reject   Review the plan\n"));
  CHECK(text.out_.contains("-  run child-1  gate spec  open   Review the spec\n"));

  // Nothing opened an engine file: it never existed.
  CHECK_FALSE(fs::exists(space.engine_database()));
}

TEST_CASE("gate list --recorded needs only CENTURION_STORE: an in-memory engine database is not consulted", "[gate][recorded]") {
  auto const space = bench{};
  record_gates(space);
  auto const listed = space.cli_over(":memory:", {"--json", "gate", "list", "root-1", "--recorded"});
  INFO(listed.err_);
  CHECK(listed.code_ == 0);
  auto const document = parse(listed.out_);
  CHECK(string_at(document, gate_named(document, "plan") + "/status") == "settled");
  // Without --recorded the command asks the engine, and an in-memory database has nothing to list.
  CHECK(space.cli_over(":memory:", {"--json", "gate", "list", "root-1"}).code_ == 1);
}

TEST_CASE("gate list --recorded without a store is an error, and an absent file lists nothing", "[gate][recorded]") {
  auto const space = bench{};

  SECTION("no store configured") {
    auto const listed = space.cli_over(":memory:", {"--json", "gate", "list", "root-1", "--recorded"}, false);
    CHECK(listed.code_ == 1);
    CHECK(listed.out_.empty());
    CHECK(listed.err_.contains("no store configured"));
  }
  SECTION("a store file that does not exist") {
    auto const listed = space.cli({"--json", "gate", "list", "root-1", "--recorded"});
    INFO(listed.err_);
    CHECK(listed.code_ == 0);
    CHECK(listed.out_ == empty_listing);
    CHECK_FALSE(fs::exists(space.store_path()));
    auto const text = space.cli({"gate", "list", "root-1", "--recorded"});
    CHECK(text.code_ == 0);
    CHECK(text.out_.empty());
  }
  CHECK_FALSE(fs::exists(space.engine_database()));
}

TEST_CASE("gate list --recorded reads a store that is behind as empty and one that is ahead as version_skew",
          "[gate][recorded]") {
  auto const space = bench{};

  SECTION("a store at migration 0002 has no gate tables") {
    write_store_with(space.store_path(), 2);
    auto const before = file_bytes(space.store_path());
    auto const listed = space.cli({"--json", "gate", "list", "root-1", "--recorded"});
    INFO(listed.err_);
    CHECK(listed.code_ == 0);
    CHECK(listed.out_ == empty_listing);
    CHECK(file_bytes(space.store_path()) == before);
  }
  SECTION("a store from a later binary") {
    write_store_from_the_future(space.store_path());
    auto const before = file_bytes(space.store_path());
    auto const listed = space.cli({"--json", "gate", "list", "root-1", "--recorded"});
    CHECK(listed.code_ == 2);
    CHECK(listed.out_.empty());
    CHECK(listed.err_.contains("store written by a newer centurion"));
    CHECK(file_bytes(space.store_path()) == before);
  }
  CHECK_FALSE(fs::exists(space.engine_database()));
}

TEST_CASE("gate list --recorded takes a root run id as it is: a child run and an unknown run list nothing", "[gate][recorded]") {
  auto const space = bench{};
  record_gates(space);

  auto const child = space.cli({"--json", "gate", "list", "child-1", "--recorded"});
  CHECK(child.code_ == 0);
  CHECK(child.out_ == R"({"format":"centurion.gates.v1","root_run_id":"child-1","gates":[],"other_interactions":[]})"
                      "\n");
  auto const unknown = space.cli({"--json", "gate", "list", "root-2", "--recorded"});
  CHECK(unknown.code_ == 0);
  CHECK(string_at(parse(unknown.out_), "/root_run_id") == "root-2");
  CHECK(absent(parse(unknown.out_), "/gates/0"));
  CHECK(space.cli({"gate", "list", "", "--recorded"}).code_ != 0);
}

TEST_CASE("gate list --recorded warns when the store names another engine database, and still lists", "[gate][recorded]") {
  auto const space = bench{};
  {
    auto writer = store::open_writer(space.store_path(), "/elsewhere/other.db");
    REQUIRE(writer.has_value());
    REQUIRE(store::put_gate(*writer, "root-1", "root-1", "phase-1.gate-1",
                            store::gate{.name_ = "plan", .summary_ = "Review the plan", .answers_ = {"approve", "reject"}})
                .has_value());
  }
  auto const listed = space.cli({"--json", "gate", "list", "root-1", "--recorded"});
  CHECK(listed.code_ == 0);
  CHECK(listed.err_.contains("warning:"));
  CHECK(string_at(parse(listed.out_), "/gates/0/name") == "plan");
}
