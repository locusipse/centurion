// `centurion eval`, through the command tree as the binary composes it. The evals run against the fake claude or
// against recordings that a first live run wrote from the fake's replies, so no login, key or network is needed. Each eval gets
// a runtime, a database and a store of its own in `--out`: the tests show that the database named by `--database` and the
// store named by `CENTURION_STORE` are never created, that one root run has one child run for each case, that the exit status
// is the verdict, that the cost ceiling stops further cases, that `--update` and `--live` alone differ, and that telemetry
// carries ids and counts only.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.runtime;
import centurion.engine.telemetry;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace elog   = centurion::engine::log;
namespace otel   = centurion::engine::telemetry;
namespace store  = centurion::store;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Sets or clears an environment variable for one scope and restores what was there.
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

/// Makes a directory the current one for one scope: discovery and eval names are relative to it.
class in_directory {
  fs::path _previous = fs::current_path();

public:
  explicit in_directory(fs::path const& where) {
    fs::current_path(where);
  }
  in_directory(in_directory const&)                    = delete;
  auto operator=(in_directory const&) -> in_directory& = delete;
  ~in_directory() {
    fs::current_path(_previous);
  }
};

auto read(fs::path const& path) -> std::string {
  auto in = std::ifstream{path, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, {}};
}

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  INFO(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto text_at(json::document const& document, std::string_view pointer) -> std::string {
  auto const value = document.root().at_pointer(pointer);
  INFO(pointer);
  REQUIRE(value.has_value());
  if (auto text = value->get<std::string_view>()) {
    return std::string{*text};
  }
  return json::minify(*value).value_or("");
}

auto number_at(json::document const& document, std::string_view pointer) -> double {
  auto const value = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<double>(); });
  INFO(pointer);
  REQUIRE(value.has_value());
  return *value;
}

auto size_at(json::document const& document, std::string_view pointer) -> std::size_t {
  auto const list = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get_array(); });
  INFO(pointer);
  REQUIRE(list.has_value());
  return list->size();
}

/// A scratch tree with the fake model CLIs in the environment, and the daemon's database and store as decoys that must stay
/// absent.
class space {
  fs::path    _root;
  environment _claude;
  environment _codex;
  environment _store;
  environment _api_key;
  environment _home;

public:
  space()
      : _root([] {
          auto pattern = (fs::temp_directory_path() / "centurion-eval-XXXXXX").string();
          REQUIRE(::mkdtemp(pattern.data()) != nullptr);
          return fs::canonical(pattern);
        }()),
        _claude("CENTURION_CLAUDE", CENTURION_FAKE_CLAUDE), _codex("CENTURION_CODEX", CENTURION_FAKE_CODEX),
        _store("CENTURION_STORE", (_root / "decoy-store.db").string()), _api_key("ANTHROPIC_API_KEY", std::nullopt),
        _home("CENTURION_HOME", (_root / "home").string()) {
  }
  space(space const&)                    = delete;
  auto operator=(space const&) -> space& = delete;
  ~space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto root() const -> fs::path const& {
    return _root;
  }
  [[nodiscard]] auto path(std::string_view relative) const -> fs::path {
    return _root / relative;
  }
  auto write(std::string_view relative, std::string_view text) const -> void {
    auto const target = path(relative);
    fs::create_directories(target.parent_path());
    auto file = std::ofstream{target, std::ios::binary | std::ios::trunc};
    file << text;
    REQUIRE(file.good());
  }

  /// Runs `centurion eval` in the scratch tree, through the application as `main` does. The database named is the daemon's:
  /// the command must never create it.
  [[nodiscard]] auto eval(std::vector<std::string> words, bool json_output = false) const -> outcome {
    auto const here = in_directory{_root};
    auto       all  = std::vector<std::string>{"centurion", "--database", (_root / "daemon.db").string()};
    if (json_output) {
      all.emplace_back("--json");
    }
    all.emplace_back("eval");
    all.insert(all.end(), words.begin(), words.end());
    auto pointers = std::vector<char const*>{};
    for (auto const& word : all) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(engine::runtime::runtime_options{}, engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  /// The daemon's database and the decoy store: neither may exist.
  [[nodiscard]] auto daemon_untouched() const -> bool {
    auto error = std::error_code{};
    return !fs::exists(_root / "daemon.db", error) && !fs::exists(_root / "daemon.db.store", error) &&
           !fs::exists(_root / "decoy-store.db", error);
  }
};

constexpr auto ask_manifest = std::string_view{
    R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"name":"ask-colour","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v11",)"
    R"("input_contract":{"schema_version":1,"additional_properties":false,"required":{"scenario":"string","tag":"string"}},)"
    R"("authorized_principals":["local"],"needs":[{"capability":"turn.call","limits":{"vendors":["claude"],)"
    R"("models":{"claude":["sonnet"]},"efforts":{"claude":["low"]},"max_budget_usd":0.5,"max_deadline_ms":120000}}]})"};

constexpr auto ask_main = std::string_view{R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())
local reply = wf.model({
  vendor = "claude", model = "sonnet", effort = "low", deadline_ms = 60000, max_budget_usd = 0.4,
  messages = { { role = "user", content = { { type = "text", text = "Colour? @turn:" .. input.scenario .. " " .. input.tag } } } },
  response_schema = {
    type = "object", required = json.array({ "colour" }), additionalProperties = false,
    properties = { colour = { type = "string" } },
  },
})
return workflow.complete(json.encode({ outcome = reply.outcome, colour = reply.structured and reply.structured.colour or "none" }))
)lua"};

/// An eval of the ask bundle: three cases, a check and a scorer with a threshold.
auto ask_eval(std::string_view extra = "", std::string_view note = "") -> std::string {
  return std::format(R"lua(
return {{
  cases = {{
    {{ name = "first", input = {{ scenario = "turn-answer", tag = "PLANTED-TAG-1" }}, expect = "teal" }},
    {{ name = "second", input = {{ scenario = "turn-answer", tag = "PLANTED-TAG-2" }}, expect = "teal" }},
    {{ name = "third", input = {{ scenario = "turn-answer", tag = "PLANTED-TAG-3" }}, expect = "teal" }},
  }},
  checks = {{
    colour = function(case, output) return output.colour == case.expect, "{}" end,
  }},
  scorers = {{
    outcome = function(case, output) return output.outcome == "completed" and 1.0 or 0.0 end,
  }},
  thresholds = {{ outcome = 0.5 }},
  {}
}}
)lua",
                     note, extra);
}

auto write_ask(space const& tree, std::string_view directory = "ask", std::string_view eval = {}) -> void {
  tree.write(std::format("{}/bundle.json", directory), ask_manifest);
  tree.write(std::format("{}/main.lua", directory), ask_main);
  tree.write(std::format("{}/main_eval.lua", directory), eval.empty() ? ask_eval() : std::string{eval});
}

/// A bundle with no model: it doubles a number, and refuses anything else at its input contract.
constexpr auto double_manifest = std::string_view{
    R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"needs":[],"name":"double-it","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v11",)"
    R"("input_contract":{"schema_version":1,"additional_properties":false,"required":{"n":"number"}},)"
    R"("authorized_principals":["local"]})"};
constexpr auto double_main = std::string_view{R"lua(
local input = json.decode(workflow.input())
return workflow.complete(json.encode({ doubled = input.n * 2 }))
)lua"};

auto write_double(space const& tree, std::string_view directory, std::string_view eval) -> void {
  tree.write(std::format("{}/bundle.json", directory), double_manifest);
  tree.write(std::format("{}/main.lua", directory), double_main);
  tree.write(std::format("{}/main_eval.lua", directory), eval);
}

constexpr auto doubling_eval = std::string_view{R"lua(
return {
  cases = {
    { name = "two", input = { n = 2 }, expect = 4 },
    { name = "three", input = { n = 3 }, expect = 6 },
  },
  checks = {
    exact = function(case, output) return output.doubled == case.expect end,
  },
}
)lua"};

auto reported(space const& tree, std::string_view out) -> json::document {
  return parse(read(tree.path(out) / "report.json"));
}

auto count_lines(fs::path const& path) -> std::size_t {
  auto in    = std::ifstream{path};
  auto line  = std::string{};
  auto count = std::size_t{};
  while (std::getline(in, line)) {
    count += line.empty() ? 0 : 1;
  }
  return count;
}

/// The eval's own store, read the way the report is.
auto store_of(fs::path const& directory) -> store::database {
  auto const database = directory / "centurion.db";
  auto       opened   = store::open_reader(directory / "store.db", store::identity_of(database));
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  return std::move((*opened)->connection_);
}

/// How many rows of the eval's engine database a query counts; the tests name the engine's table, the command never does.
auto engine_count(fs::path const& database, std::string const& where) -> int {
  sqlite3* handle = nullptr;
  REQUIRE(sqlite3_open_v2(database.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  auto          count     = 0;
  auto          query     = std::string{"select count(*) from workflow_runs where "} + where;
  sqlite3_stmt* statement = nullptr;
  REQUIRE(sqlite3_prepare_v2(handle, query.c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  count = sqlite3_column_int(statement, 0);
  sqlite3_finalize(statement);
  sqlite3_close(handle);
  return count;
}

} // namespace

TEST_CASE("an eval finds its files, skips what a package should not hold, and names an eval by its path", "[eval][discover]") {
  auto const tree = space{};
  write_double(tree, "a", doubling_eval);
  write_double(tree, "deep/b", doubling_eval);
  write_double(tree, "deep/_hidden", doubling_eval);
  write_double(tree, "deep/.dot", doubling_eval);
  write_double(tree, "deep/testdata/c", doubling_eval);
  tree.write("deep/notes_eval.txt", "not an eval");

  SECTION("./... finds each eval file below, in order, and nothing in an underscore, dot or testdata folder") {
    auto const result = tree.eval({"--out", "out", "./..."});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 0);
    auto const report = reported(tree, "out");
    REQUIRE(size_at(report, "/evals") == 2);
    CHECK(text_at(report, "/evals/0/name") == "a/main");
    CHECK(text_at(report, "/evals/1/name") == "deep/b/main");
  }
  SECTION("with no package it is ./...") {
    auto const result = tree.eval({"--out", "out"});
    CHECK(result.code_ == 0);
    CHECK(size_at(reported(tree, "out"), "/evals") == 2);
  }
  SECTION("a directory is its own files only, and a file is itself") {
    CHECK(tree.eval({"--out", "one", "a"}).code_ == 0);
    CHECK(size_at(reported(tree, "one"), "/evals") == 1);
    CHECK(tree.eval({"--out", "two", "deep/b/main_eval.lua"}).code_ == 0);
    CHECK(text_at(reported(tree, "two"), "/evals/0/name") == "deep/b/main");
    auto const none = tree.eval({"--out", "three", "deep"});
    CHECK(none.code_ == 2);
    CHECK(none.err_.contains("no eval file found"));
  }
  SECTION("several packages, and dir/..., are joined by the command line") {
    auto const result = tree.eval({"--out", "out", "a", "deep/..."});
    CHECK(result.code_ == 0);
    CHECK(size_at(reported(tree, "out"), "/evals") == 2);
  }
  SECTION("--run selects evals by name and cases by eval:case") {
    CHECK(tree.eval({"--out", "one", "--run", "^deep", "./..."}).code_ == 0);
    auto const first = reported(tree, "one");
    REQUIRE(size_at(first, "/evals") == 1);
    CHECK(text_at(first, "/evals/0/name") == "deep/b/main");
    CHECK(size_at(first, "/evals/0/cases") == 2);
    CHECK(tree.eval({"--out", "two", "--run", "^a/main:two$", "./..."}).code_ == 0);
    auto const second = reported(tree, "two");
    REQUIRE(size_at(second, "/evals") == 1);
    REQUIRE(size_at(second, "/evals/0/cases") == 1);
    CHECK(text_at(second, "/evals/0/cases/0/name") == "two");
    auto const none = tree.eval({"--out", "three", "--run", "nothing-matches", "./..."});
    CHECK(none.code_ == 2);
    CHECK(none.err_.contains("selects no eval or case"));
  }
  CHECK(tree.daemon_untouched());
}

TEST_CASE("one root run has one child run for each case, and the verdict is the exit status", "[eval][run]") {
  auto const tree = space{};
  write_double(tree, "ok", doubling_eval);
  write_double(tree, "bad",
               R"lua(
return {
  cases = {
    { name = "right", input = { n = 2 }, expect = 4 },
    { name = "wrong", input = { n = 3 }, expect = 7 },
  },
  checks = { exact = function(case, output) return output.doubled == case.expect, "wanted " .. case.expect end },
}
)lua");

  SECTION("every case passes: exit 0, a root run, a child for each case, rows in the eval's own store") {
    auto const result = tree.eval({"--out", "out", "ok"});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 0);
    CHECK(result.out_.contains("\u2713 two"));
    CHECK(result.out_.contains("2 passed, 0 failed"));
    // The file made no model call, so the report has no figures for them, and no run id without --verbose.
    CHECK_FALSE(result.out_.contains("model calls"));
    CHECK_FALSE(result.out_.contains("tokens"));
    CHECK_FALSE(result.out_.contains("run "));
    auto const report = reported(tree, "out");
    CHECK(text_at(report, "/format") == "centurion.eval.v1");
    CHECK(text_at(report, "/mode") == "replay");
    CHECK(number_at(report, "/totals/passed") == 2);
    CHECK(text_at(report, "/evals/0/status") == "completed");
    auto const root   = text_at(report, "/evals/0/root_run_id");
    auto const first  = text_at(report, "/evals/0/cases/0/run_id");
    auto const second = text_at(report, "/evals/0/cases/1/run_id");
    CHECK(first != second);
    CHECK(first != root);
    auto const database = tree.path("out") / "01-ok-main" / "centurion.db";
    CHECK(engine_count(database, "parent_run_id is null") == 1);
    CHECK(engine_count(database, "parent_run_id = '" + root + "'") == 2);
    auto       connection = store_of(tree.path("out") / "01-ok-main");
    auto const rows       = store::list_eval_cases(connection, root);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 2);
    CHECK(rows->at(0).content_.name_ == "two");
    CHECK(rows->at(0).content_.verdict_ == "pass");
    CHECK(rows->at(0).writer_run_id_ == root);
    // Each row holds its case's own run, the child the engine made for it, and the report's run ids are the rows'.
    CHECK(rows->at(0).content_.case_run_id_ == std::optional<std::string>{first});
    CHECK(rows->at(1).content_.case_run_id_ == std::optional<std::string>{second});
    CHECK(engine_count(database, "id = '" + first + "' and parent_run_id = '" + root + "'") == 1);
    CHECK(engine_count(database, "id = '" + second + "' and parent_run_id = '" + root + "'") == 1);
    auto const summary = store::get_eval_summary(connection, root);
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    CHECK((*summary)->content_.mode_ == "replay");
    CHECK((*summary)->content_.cases_ == 2);
    CHECK((*summary)->content_.passed_ == 2);
    CHECK((*summary)->content_.eval_sha256_ == engine::crypto::sha256_hex(read(tree.path("ok/main_eval.lua"))));
  }
  SECTION("a case that fails: exit 1, and the scorer's note is in the report") {
    auto const result = tree.eval({"--out", "out", "bad"});
    CHECK(result.code_ == 1);
    CHECK(result.out_.contains("\u2717 wrong"));
    CHECK(result.out_.contains("wanted 7"));
    // The note of a check that held stays out of the text report; the JSON report keeps it.
    CHECK_FALSE(result.out_.contains("wanted 4"));
    CHECK(result.out_.contains("1 passed, 1 failed"));
    auto const report = reported(tree, "out");
    CHECK(number_at(report, "/totals/passed") == 1);
    CHECK(number_at(report, "/totals/failed") == 1);
    CHECK(text_at(report, "/evals/0/cases/0/scores/0/note") == "wanted 4");
    CHECK(text_at(report, "/evals/0/cases/1/verdict") == "fail");
    CHECK(text_at(report, "/evals/0/cases/1/scores/0/note") == "wanted 7");
  }
  SECTION("a score under its threshold fails its case, though no boolean scorer failed") {
    write_double(tree, "scored",
                 R"lua(
return {
  cases = {
    { name = "close", input = { n = 2 }, expect = 4 },
    { name = "far", input = { n = 3 }, expect = 600 },
  },
  scorers = {
    nearness = function(case, output) return math.min(output.doubled, case.expect) / math.max(output.doubled, case.expect), "near" end,
  },
  thresholds = { nearness = 0.9 },
}
)lua");
    auto const result = tree.eval({"--out", "out", "scored"});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    CHECK(result.out_.contains("\u2717 far"));
    CHECK(result.out_.contains("\u2717 nearness   0.01 (< 0.90)  near"));
    auto const report = reported(tree, "out");
    CHECK(number_at(report, "/totals/passed") == 1);
    CHECK(number_at(report, "/totals/failed") == 1);
    CHECK(text_at(report, "/evals/0/cases/0/verdict") == "pass");
    CHECK(text_at(report, "/evals/0/cases/1/verdict") == "fail");
    CHECK(text_at(report, "/evals/0/cases/1/scores/0/kind") == "score");
    CHECK(text_at(report, "/evals/0/cases/1/scores/0/met") == "false");
    CHECK(number_at(report, "/evals/0/cases/1/scores/0/score") < 0.9);
    CHECK(number_at(report, "/evals/0/cases/1/scores/0/threshold") == 0.9);
    auto       connection = store_of(tree.path("out") / "01-scored-main");
    auto const rows       = store::list_eval_cases(connection, text_at(report, "/evals/0/root_run_id"));
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 2);
    CHECK(rows->at(1).content_.verdict_ == "fail");
    CHECK_FALSE(rows->at(1).content_.scores_.at(0).met_);
  }
  SECTION("a case whose run does not complete is an error, and so is a check that raises") {
    write_double(tree, "broken",
                 R"lua(
return {
  cases = {
    { name = "refused", input = { n = "not a number" } },
    { name = "raises", input = { n = 1 } },
  },
  checks = { exact = function(case, output) if case.name == "raises" then error("boom") end return true end },
}
)lua");
    auto const result = tree.eval({"--out", "out", "broken"});
    CHECK(result.code_ == 1);
    auto const report = reported(tree, "out");
    CHECK(text_at(report, "/evals/0/cases/0/verdict") == "error");
    CHECK(text_at(report, "/evals/0/cases/1/verdict") == "error");
    CHECK(text_at(report, "/evals/0/cases/1/note").contains("boom"));
    CHECK(number_at(report, "/totals/errors") == 2);
  }
  SECTION("--json prints the report that is kept in the output directory") {
    auto const result = tree.eval({"--out", "out", "ok"}, true);
    CHECK(result.code_ == 0);
    CHECK(result.out_ == read(tree.path("out") / "report.json"));
    CHECK(text_at(parse(result.out_), "/exit") == "0");
  }
  CHECK(tree.daemon_untouched());
}

TEST_CASE("a usage error or an eval that does not load exits 2 before anything runs", "[eval][exit]") {
  auto const tree = space{};
  write_double(tree, "ok", doubling_eval);

  SECTION("nothing to find") {
    auto const result = tree.eval({"--out", "out", "nowhere"});
    CHECK(result.code_ == 2);
  }
  SECTION("a file that does not compile") {
    tree.write("broken/main_eval.lua", "return {");
    auto const result = tree.eval({"--out", "out", "broken"});
    CHECK(result.code_ == 2);
    CHECK(result.err_.contains("broken/main"));
  }
  SECTION("a file that names no target and has no bundle beside it") {
    tree.write("lonely/main_eval.lua", std::string{doubling_eval});
    auto const result = tree.eval({"--out", "out", "lonely"});
    CHECK(result.code_ == 2);
    CHECK(result.err_.contains("names no target"));
  }
  SECTION("a file that names another bundle as its target is refused as invalid input") {
    write_double(
        tree, "other",
        R"lua(return { target = { bundle = "../ok" }, cases = {{ name = "a", input = { n = 1 } }}, checks = { x = function() return true end } })lua");
    auto const result = tree.eval({"--out", "out", "other"});
    CHECK(result.code_ == 2);
    CHECK(result.err_.contains("target.bundle is not supported"));
    CHECK(result.err_.contains("target = {activity"));
    CHECK_FALSE(fs::exists(tree.path("out")));
  }
  SECTION("a target that is not an activity string, or has another key") {
    write_double(
        tree, "plain",
        R"lua(return { target = {}, cases = {{ name = "a", input = { n = 1 } }}, checks = { x = function() return true end } })lua");
    CHECK(tree.eval({"--out", "out", "plain"}).code_ == 2);
    write_double(
        tree, "extra",
        R"lua(return { target = { activity = "centurion.read_file@1", bundle = "x" }, cases = {{ name = "a", input = { n = 1 } }}, checks = { x = function() return true end } })lua");
    CHECK(tree.eval({"--out", "out2", "extra"}).code_ == 2);
  }
  SECTION("a file with an unknown key, no scorer, or no case") {
    write_double(
        tree, "key",
        R"lua(return { cases = {{ name = "a", input = { n = 1 } }}, checks = { x = function() return true end }, surprise = 1 })lua");
    CHECK(tree.eval({"--out", "out", "key"}).code_ == 2);
    write_double(tree, "nosc", R"lua(return { cases = {{ name = "a", input = { n = 1 } }}, scorers = {} })lua");
    CHECK(tree.eval({"--out", "out2", "nosc"}).code_ == 2);
    write_double(tree, "nocase", R"lua(return { cases = {}, checks = { x = function() return true end } })lua");
    CHECK(tree.eval({"--out", "out3", "nocase"}).code_ == 2);
    write_double(
        tree, "twice",
        R"lua(return { cases = {{ name = "a", input = { n = 1 } }, { name = "a", input = { n = 2 } }}, checks = { x = function() return true end } })lua");
    CHECK(tree.eval({"--out", "out4", "twice"}).code_ == 2);
  }
  SECTION("more than 64 cases is refused before anything starts") {
    write_double(tree, "many",
                 R"lua(
local cases = {}
for index = 1, 65 do cases[index] = { name = "case-" .. index, input = { n = index } } end
return { cases = cases, checks = { x = function() return true end } }
)lua");
    auto const result = tree.eval({"--out", "out", "many"});
    CHECK(result.code_ == 2);
    CHECK(result.err_.contains("at most 64"));
    CHECK_FALSE(fs::exists(tree.path("out")));
  }
  SECTION("options that do not go together, or do not parse") {
    CHECK(tree.eval({"--model", "claude=haiku", "ok"}).code_ == 2);
    CHECK(tree.eval({"--update", "ok"}).code_ == 2);
    CHECK(tree.eval({"--live", "--model", "gemini=x", "--max-usd", "1", "ok"}).code_ == 2);
    CHECK(tree.eval({"--max-usd", "plenty", "ok"}).code_ == 2);
    CHECK(tree.eval({"--concurrency", "0", "ok"}).code_ == 2);
    CHECK(tree.eval({"--run", "(", "ok"}).code_ == 2);
    CHECK(tree.eval({"--live", "--update", "--max-usd", "1", "--run", "a", "ok"}).code_ == 2);
  }
  SECTION("an output directory that is not empty") {
    tree.write("busy/file", "x");
    CHECK(tree.eval({"--out", "busy", "ok"}).code_ == 2);
  }
  CHECK_FALSE(fs::exists(tree.path("out")));
  CHECK(tree.daemon_untouched());
}

/// Answers the next approval questions with what is typed, or has no terminal.
class typed {
public:
  int         asked_{0}; ///< How many questions were asked.
  std::string question_; ///< The last one.

  /// Takes every question of the case.
  /// @param types What is typed at each, or nothing for no terminal.
  explicit typed(std::optional<std::string> types) {
    app::set_approval_prompt([this, types](std::ostream&, std::string_view question) {
      ++asked_;
      question_ = question;
      return types;
    });
  }
  /// Not copied.
  typed(typed const&)                    = delete;
  auto operator=(typed const&) -> typed& = delete;
  ~typed() {
    app::set_approval_prompt({});
  }
};

TEST_CASE("a case's file, a relative grant and an activity target", "[eval][target]") {
  auto const tree = space{};
  tree.write("read/testdata/main_eval/repo/README.md", "Teal is the colour.\n");
  {
    auto const repository = tree.path("read/testdata/main_eval/repo").string();
    auto const git        = "git -C '" + repository + "' ";
    REQUIRE(std::system(("git init -q -b main '" + repository + "' && " + git + "add -A && " + git +
                         "-c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init")
                            .c_str()) == 0);
  }
  tree.write("read/testdata/main_eval/cases/one.json", R"({"name":"readme","input":{"path":"README.md"},"expect":"Teal"})");
  tree.write("read/testdata/main_eval/cases/two.json", R"({"input":{"path":"missing.md"},"expect":"none"})");
  tree.write("read/main_eval.lua", R"lua(
return {
  target = { activity = "centurion.read_file@1" },
  grants = { { capability = "workspace.read", limits = { repository = "repo" } } },
  cases_from = { "cases/one.json", "cases/two.json" },
  checks = {
    read = function(case, output)
      if case.expect == "none" then return output.outcome == "not_found" end
      return output.outcome == "read" and output.content == "Teal is the colour.\n"
    end,
  },
}
)lua");
  auto const approved = typed{"yes"};
  auto const result   = tree.eval({"--out", "out", "read"});
  INFO(result.out_ << result.err_);
  CHECK(result.code_ == 0);
  auto const report = reported(tree, "out");
  CHECK(number_at(report, "/totals/passed") == 2);
  CHECK(text_at(report, "/evals/0/cases/0/name") == "readme");
  CHECK(text_at(report, "/evals/0/cases/1/name") == "two");
  auto const one   = engine::crypto::sha256_hex(read(tree.path("read/testdata/main_eval/cases/one.json")));
  auto const files = report.root().at_pointer("/evals/0/case_files").and_then([](json::value v) { return v.get_object(); });
  REQUIRE(files.has_value());
  auto found = std::map<std::string, std::string>{};
  for (auto const member : *files) {
    found.emplace(std::string{member.key_}, member.value_.get<std::string>().value_or(""));
  }
  CHECK(found["cases/one.json"] == one);
  CHECK(found.size() == 2);
  CHECK(tree.daemon_untouched());
}

TEST_CASE("an eval asks once, before its first case, for what its flags do not allow", "[eval][grants]") {
  auto const tree = space{};
  for (auto const* name : {"first", "second"}) {
    auto const directory = std::string{name};
    tree.write(directory + "/testdata/main_eval/repo/README.md", "Teal.\n");
    REQUIRE(std::system(("git init -q -b main '" + tree.path(directory + "/testdata/main_eval/repo").string() + "'").c_str()) ==
            0);
    tree.write(directory + "/main_eval.lua", R"lua(
return {
  target = { activity = "centurion.read_file@1" },
  grants = { { capability = "workspace.read", limits = { repository = "repo" } } },
  cases = { { name = "one", input = { path = "README.md" } } },
  checks = { read = function(case, output) return output.outcome == "read" end },
}
)lua");
  }
  auto const config = tree.path("home/config.toml");
  auto const first  = tree.path("first/testdata/main_eval/repo").string();
  auto const second = tree.path("second/testdata/main_eval/repo").string();

  // A list that names the folders for some workflow counts for nothing here, and is never written.
  tree.write("home/config.toml",
             std::format("[grant_folder.\"x\"]\npath = \"{}\"\nworkflow = \"centurion.eval@1\"\ndigest = \"{}\"\n", first,
                         std::string(64, 'a')));
  auto const before = read(config);

  // With no terminal and no flag nothing runs, and the message says what to add to the command.
  {
    auto const nobody = typed{std::nullopt};
    auto const result = tree.eval({"--out", "out", "./..."});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    CHECK(result.err_.contains("nothing was run"));
    CHECK(result.err_.contains("--allow-folder " + first));
    CHECK(result.err_.contains("--allow-folder " + second));
    CHECK_FALSE(result.err_.contains("config.toml"));
    CHECK_FALSE(fs::exists(tree.path("out")));
  }
  // Anything but yes is a no.
  {
    auto const refused = typed{"y"};
    auto const result  = tree.eval({"--out", "out", "./..."});
    CHECK(refused.asked_ == 1);
    CHECK(result.code_ == 1);
    CHECK_FALSE(fs::exists(tree.path("out")));
  }
  // One question for both evals, then they run; nothing is stored, so the next command asks again.
  {
    auto const approved = typed{"yes"};
    auto const result   = tree.eval({"--out", "out", "./..."});
    INFO(result.out_ << result.err_);
    CHECK(approved.asked_ == 1);
    CHECK(approved.question_.contains("for this command only"));
    CHECK(approved.question_.contains("stored nowhere"));
    // Each folder is followed by the evals that need it, and by no other.
    auto const one = approved.question_.find(first);
    auto const two = approved.question_.find(second);
    REQUIRE(one < two);
    auto const under_first  = approved.question_.substr(one, two - one);
    auto const under_second = approved.question_.substr(two);
    CHECK(under_first.contains("needed by "));
    CHECK(under_first.contains("first/main"));
    CHECK_FALSE(under_first.contains("second/main"));
    CHECK(under_second.contains("needed by "));
    CHECK(under_second.contains("second/main"));
    CHECK(result.code_ == 0);
    auto const again = tree.eval({"--out", "again", "./..."});
    INFO(again.out_ << again.err_);
    CHECK(approved.asked_ == 2);
    CHECK(again.code_ == 0);
  }
  // A flag allows what it names and no more.
  {
    auto const half   = typed{std::nullopt};
    auto const result = tree.eval({"--allow-folder", first, "--out", "half", "./..."});
    INFO(result.out_ << result.err_);
    CHECK(half.asked_ == 1);
    CHECK_FALSE(half.question_.contains(first));
    CHECK(half.question_.contains(second));
    CHECK(result.code_ == 1);
    CHECK_FALSE(fs::exists(tree.path("half")));
  }
  // What the flags cover, also by a folder above, asks nothing and needs no terminal.
  {
    auto const nobody = typed{std::nullopt};
    auto const result =
        tree.eval({"--allow-folder", tree.path("first").string(), "--allow-folder", second, "--out", "flags", "./..."});
    INFO(result.out_ << result.err_);
    CHECK(nobody.asked_ == 0);
    CHECK(result.code_ == 0);
  }
  for (auto const* wrong : {"/", "no-such-folder"}) {
    auto const result = tree.eval({"--allow-folder", wrong, "--out", "wrong", "./..."});
    CHECK(result.code_ == 2);
    CHECK_FALSE(fs::exists(tree.path("wrong")));
  }
  CHECK(read(config) == before);
  CHECK(tree.daemon_untouched());
}

TEST_CASE("live evals, recordings and replay: --live alone leaves them, --update rewrites them, replay needs no model",
          "[eval][live]") {
  auto const tree = space{};
  write_ask(tree);
  auto const recordings = tree.path("ask/testdata/main_eval/recordings.jsonl");

  SECTION("a replay with no recordings errors every case, naming the turn") {
    auto const result = tree.eval({"--out", "out", "ask"});
    CHECK(result.code_ == 1);
    auto const report = reported(tree, "out");
    CHECK(number_at(report, "/totals/errors") == 3);
    CHECK_FALSE(fs::exists(recordings));
  }
  SECTION("a live eval that may call claude needs --max-usd, and nothing starts without it") {
    auto const result = tree.eval({"--live", "--out", "out", "ask"});
    CHECK(result.code_ == 2);
    CHECK(result.err_.contains("--max-usd"));
    CHECK_FALSE(fs::exists(tree.path("out")));
  }
  SECTION("--live alone calls the model and leaves the recordings, --update writes them, replay then passes with no model") {
    auto const live = tree.eval({"--live", "--max-usd", "1", "--out", "live", "ask"});
    INFO(live.out_ << live.err_);
    CHECK(live.code_ == 0);
    CHECK(live.out_.contains("estimate from the recordings: unknown"));
    CHECK_FALSE(fs::exists(recordings));
    auto const first = reported(tree, "live");
    CHECK(text_at(first, "/mode") == "live");
    CHECK(number_at(first, "/evals/0/metrics/calls") == 3);
    CHECK(number_at(first, "/spent_usd") > 0);
    CHECK(text_at(first, "/evals/0/recordings/written") == "null");

    auto const update = tree.eval({"--live", "--update", "--max-usd", "1", "--out", "update", "ask"});
    INFO(update.out_ << update.err_);
    CHECK(update.code_ == 0);
    REQUIRE(fs::exists(recordings));
    CHECK(count_lines(recordings) == 3);
    CHECK(number_at(reported(tree, "update"), "/evals/0/recordings/written") == 3);
    auto const written = read(recordings);

    // A live run without --update leaves the file as it is, and its estimate is what the recordings cost.
    auto const again = tree.eval({"--live", "--max-usd", "1", "--out", "again", "ask"});
    CHECK(again.code_ == 0);
    CHECK(again.out_.contains("estimate from the recordings: $0.0"));
    CHECK(read(recordings) == written);

    // A replay needs no claude at all: the fake is out of reach, and the turns come from the file.
    auto const nowhere  = environment{"CENTURION_CLAUDE", "/nonexistent/claude"};
    auto const replayed = tree.eval({"--out", "replayed", "ask"});
    INFO(replayed.out_ << replayed.err_);
    CHECK(replayed.code_ == 0);
    auto const report = reported(tree, "replayed");
    CHECK(text_at(report, "/mode") == "replay");
    CHECK(number_at(report, "/evals/0/metrics/calls") == 0);
    CHECK(number_at(report, "/evals/0/metrics/replayed_calls") == 3);
    // The text report prints the file's tokens as the JSON report has them.
    CHECK(replayed.out_.contains("  model calls: 0 real, 3 replayed;"));
    CHECK(replayed.out_.contains("  tokens: in "));
    CHECK(number_at(report, "/spent_usd") == 0);
    CHECK(text_at(report, "/evals/0/recordings/sha256") == engine::crypto::sha256_hex(written));
    auto connection = store_of(tree.path("replayed") / "01-ask-main");
    auto rows       = store::model_calls(connection, text_at(report, "/evals/0/root_run_id"));
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 3);
    CHECK(std::ranges::all_of(*rows, [](auto const& row) { return row.implementation_ == "replay"; }));
    auto const summary = store::get_eval_summary(connection, text_at(report, "/evals/0/root_run_id"));
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    CHECK((*summary)->content_.recordings_sha256_ == std::optional<std::string>{engine::crypto::sha256_hex(written)});
  }
  CHECK(tree.daemon_untouched());
}

TEST_CASE("a judge turn from a scorer is recorded in a live run and replayed", "[eval][judge]") {
  auto const tree = space{};
  write_ask(tree, "judge", R"lua(
local wf = require("centurion.workflow")
return {
  cases = {
    { name = "first", input = { scenario = "turn-answer", tag = "one" } },
    { name = "second", input = { scenario = "turn-answer", tag = "two" } },
  },
  checks = {
    judged = function(case, output)
      local reply = wf.model({
        vendor = "claude", model = "sonnet", effort = "low", deadline_ms = 60000, max_budget_usd = 0.4,
        messages = { { role = "user", content = { { type = "text", text = "Is it teal? " .. case.name .. " @turn:turn-answer" } } } },
        response_schema = {
          type = "object", required = json.array({ "colour" }), additionalProperties = false,
          properties = { colour = { type = "string" } },
        },
      })
      return reply.structured ~= nil and reply.structured.colour == "teal", "the judge said " .. tostring(reply.structured and reply.structured.colour)
    end,
  },
}
)lua");
  auto const live = tree.eval({"--live", "--update", "--max-usd", "1", "--out", "live", "judge"});
  INFO(live.out_ << live.err_);
  CHECK(live.code_ == 0);
  // Two target turns and two judge turns: four calls of one root run, all counted.
  CHECK(number_at(reported(tree, "live"), "/evals/0/metrics/calls") == 4);
  CHECK(count_lines(tree.path("judge/testdata/main_eval/recordings.jsonl")) == 4);

  auto const nowhere  = environment{"CENTURION_CLAUDE", "/nonexistent/claude"};
  auto const replayed = tree.eval({"--out", "replayed", "judge"});
  INFO(replayed.out_ << replayed.err_);
  CHECK(replayed.code_ == 0);
  auto const report = reported(tree, "replayed");
  CHECK(number_at(report, "/evals/0/metrics/replayed_calls") == 4);
  CHECK(text_at(report, "/evals/0/cases/0/scores/0/note") == "the judge said teal");
  CHECK(tree.daemon_untouched());
}

TEST_CASE("a live eval with a model override uses that model for the vendor in every turn", "[eval][model]") {
  auto const tree = space{};
  write_ask(tree);
  auto const result = tree.eval({"--live", "--model", "claude=haiku", "--max-usd", "1", "--out", "out", "ask"});
  INFO(result.out_ << result.err_);
  CHECK(result.code_ == 0);
  auto const report = reported(tree, "out");
  CHECK(text_at(report, "/models/claude") == "haiku");
  auto       connection = store_of(tree.path("out") / "01-ask-main");
  auto const summary    = store::get_eval_summary(connection, text_at(report, "/evals/0/root_run_id"));
  REQUIRE(summary.has_value());
  REQUIRE(summary->has_value());
  CHECK((*summary)->content_.models_.at("claude") == "haiku");
  auto rows = store::model_calls(connection, text_at(report, "/evals/0/root_run_id"));
  REQUIRE(rows.has_value());
  REQUIRE(rows->size() == 3);
  CHECK(std::ranges::all_of(*rows, [](auto const& row) { return row.outcome_ == "completed"; }));
  // The bundle asks for sonnet and the eval's grant names only haiku, so every turn passed because the override changed it
  // (the wrapper itself is tested in the host library). A vendor the grant does not allow is a usage error.
  CHECK(tree.eval({"--live", "--model", "codex=gpt-6.2-astra", "--max-usd", "1", "--out", "other", "ask"}).code_ == 2);
}

TEST_CASE("the cost ceiling: an estimate above it is refused, no case starts after it, and the overrun is stated",
          "[eval][cost]") {
  auto const tree = space{};
  write_ask(tree);

  SECTION("no further case starts once the spend reaches the ceiling, and the rest are skipped") {
    // One turn costs $0.0055 in the fake; one case at a time, the first reaches a ceiling of $0.005.
    auto const result = tree.eval({"--live", "--max-usd", "0.005", "--concurrency", "1", "--out", "out", "ask"});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    auto const report = reported(tree, "out");
    CHECK(text_at(report, "/evals/0/cases/0/verdict") == "pass");
    CHECK(text_at(report, "/evals/0/cases/1/verdict") == "skipped");
    CHECK(text_at(report, "/evals/0/cases/2/verdict") == "skipped");
    CHECK(number_at(report, "/totals/skipped") == 2);
    CHECK(number_at(report, "/evals/0/metrics/calls") == 1);
    CHECK(number_at(report, "/ceiling_usd") == 0.005);
    CHECK(number_at(report, "/spent_usd") > 0.005);
    CHECK(number_at(report, "/overrun_usd") > 0.0);
    CHECK(result.out_.contains("overrun"));
    auto       connection = store_of(tree.path("out") / "01-ask-main");
    auto const summary    = store::get_eval_summary(connection, text_at(report, "/evals/0/root_run_id"));
    REQUIRE(summary.has_value());
    REQUIRE(summary->has_value());
    CHECK((*summary)->content_.ceiling_usd_ == std::optional<double>{0.005});
    CHECK((*summary)->content_.skipped_ == 2);
    // A case that never started has no run: its row holds none, and neither does the report.
    auto const rows = store::list_eval_cases(connection, text_at(report, "/evals/0/root_run_id"));
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 3);
    CHECK(rows->at(0).content_.case_run_id_.has_value());
    CHECK_FALSE(rows->at(1).content_.case_run_id_.has_value());
    CHECK_FALSE(rows->at(2).content_.case_run_id_.has_value());
    CHECK(text_at(report, "/evals/0/cases/0/run_id") == *rows->at(0).content_.case_run_id_);
    CHECK_FALSE(report.root()
                    .at_pointer("/evals/0/cases/1/run_id")
                    .and_then([](json::value v) { return v.get<std::string_view>(); })
                    .has_value());
  }
  SECTION("--update rewrites nothing when a case did not run") {
    auto const result = tree.eval({"--live", "--update", "--max-usd", "0.005", "--concurrency", "1", "--out", "out", "ask"});
    CHECK(result.code_ == 1);
    CHECK_FALSE(fs::exists(tree.path("ask/testdata/main_eval/recordings.jsonl")));
    CHECK(text_at(reported(tree, "out"), "/evals/0/recordings/note").contains("not updated"));
  }
  SECTION("an estimate above the ceiling is refused before any run starts") {
    REQUIRE(tree.eval({"--live", "--update", "--max-usd", "1", "--out", "first", "ask"}).code_ == 0);
    auto const nowhere = environment{"CENTURION_CLAUDE", "/nonexistent/claude"};
    auto const result  = tree.eval({"--live", "--max-usd", "0.01", "--out", "second", "ask"});
    CHECK(result.code_ == 2);
    CHECK(result.err_.contains("above --max-usd"));
    CHECK_FALSE(fs::exists(tree.path("second")));
  }
  CHECK(tree.daemon_untouched());
}

TEST_CASE("telemetry carries ids and counts, and no name, input, output or note", "[eval][telemetry]") {
  struct captured {
    std::mutex                      mutex_;
    std::vector<otel::span>         spans_;
    std::vector<otel::metric_point> points_;
    std::vector<otel::log_record>   logs_;
  };
  struct capture final : otel::exporter {
    std::shared_ptr<captured> into_;
    explicit capture(std::shared_ptr<captured> into) : into_(std::move(into)) {
    }
    auto export_spans(std::span<otel::span const> batch, std::chrono::steady_clock::time_point) -> bool override {
      auto const lock = std::scoped_lock{into_->mutex_};
      into_->spans_.insert(into_->spans_.end(), batch.begin(), batch.end());
      return true;
    }
    auto export_metrics(std::span<otel::metric_point const> batch, std::chrono::steady_clock::time_point) -> bool override {
      auto const lock = std::scoped_lock{into_->mutex_};
      into_->points_.insert(into_->points_.end(), batch.begin(), batch.end());
      return true;
    }
    auto export_logs(std::span<otel::log_record const> batch, std::chrono::steady_clock::time_point) -> bool override {
      auto const lock = std::scoped_lock{into_->mutex_};
      into_->logs_.insert(into_->logs_.end(), batch.begin(), batch.end());
      return true;
    }
  };

  auto const tree = space{};
  // The ask eval, with a judge on each case: its reply ("teal", structured) is what its scorer's note carries.
  write_ask(tree, "ask", R"lua(
local wf = require("centurion.workflow")
return {
  cases = {
    { name = "first", input = { scenario = "turn-answer", tag = "PLANTED-TAG-1" }, expect = "teal" },
    { name = "second", input = { scenario = "turn-answer", tag = "PLANTED-TAG-2" }, expect = "teal" },
    { name = "third", input = { scenario = "turn-answer", tag = "PLANTED-TAG-3" }, expect = "teal" },
  },
  checks = {
    colour = function(case, output) return output.colour == case.expect, "PLANTED-NOTE" end,
    judged = function(case, output)
      local reply = wf.model({
        vendor = "claude", model = "sonnet", effort = "low", deadline_ms = 60000, max_budget_usd = 0.4,
        messages = { { role = "user", content = { { type = "text", text = "PLANTED-JUDGE-PROMPT " .. case.name .. " @turn:turn-answer" } } } },
        response_schema = {
          type = "object", required = json.array({ "colour" }), additionalProperties = false,
          properties = { colour = { type = "string" } },
        },
      })
      return reply.structured ~= nil and reply.structured.colour == "teal", "PLANTED-JUDGE-REPLY " .. tostring(reply.structured and reply.structured.colour)
    end,
  },
}
)lua");
  REQUIRE(tree.eval({"--live", "--update", "--max-usd", "1", "--out", "record", "ask"}).code_ == 0);

  auto const seen     = std::make_shared<captured>();
  auto const pipeline = std::make_shared<otel::pipeline>(std::make_unique<capture>(seen));
  otel::install(pipeline);
  // The engine's log records reach the pipeline only through the OTLP log sink, as `centuriond` installs it: do the same.
  elog::set_sink(otel::log_sink(elog::stderr_sink()));
  auto const result = tree.eval({"--out", "out", "ask"});
  REQUIRE(pipeline->flush(std::chrono::seconds{5}));
  elog::set_sink({});
  otel::install({});
  CHECK(result.code_ == 0);

  auto const lock      = std::scoped_lock{seen->mutex_};
  auto const root      = text_at(reported(tree, "out"), "/evals/0/root_run_id");
  auto       eval_span = std::optional<otel::span>{};
  for (auto const& span : seen->spans_) {
    if (span.name_ == "centurion.eval") {
      eval_span = span;
    }
  }
  REQUIRE(eval_span.has_value());
  auto const attribute = [&](std::string_view key) -> std::string {
    for (auto const& each : eval_span->attributes_) {
      if (each.key_ == key) {
        return std::visit([](auto const& value) { return std::format("{}", value); }, each.value_);
      }
    }
    return {};
  };
  CHECK(attribute("root_run_id") == root);
  CHECK(attribute("mode") == "replay");
  CHECK(attribute("cases") == "3");
  CHECK(attribute("passed") == "3");
  CHECK(attribute("failed") == "0");
  auto counted = 0.0;
  for (auto const& point : seen->points_) {
    if (point.name_ == "centurion.eval.cases") {
      counted += point.value_;
      CHECK(point.attributes_.size() == 2);
    }
  }
  CHECK(counted == 3.0);

  // One span for each case, under the eval's span: the case's index, the digest of its name, its verdict and a link to the
  // case's run; the file is named by its digest.
  CHECK(attribute("path_sha256").size() == 64);
  auto case_spans = std::vector<otel::span>{};
  for (auto const& span : seen->spans_) {
    if (span.name_ == "centurion.eval.case") {
      case_spans.push_back(span);
    }
  }
  REQUIRE(case_spans.size() == 3);
  for (auto const& span : case_spans) {
    auto const get = [&](std::string_view key) -> std::string {
      for (auto const& each : span.attributes_) {
        if (each.key_ == key) {
          return std::visit([](auto const& value) { return std::format("{}", value); }, each.value_);
        }
      }
      return {};
    };
    CHECK(span.parent_span_id_ == eval_span->span_id_);
    CHECK(span.trace_id_ == eval_span->trace_id_);
    CHECK(get("case_key_sha256").size() == 64);
    CHECK(get("verdict") == "pass");
    CHECK_FALSE(get("case_index").empty());
    CHECK_FALSE(get("duration_ms").empty());
    CHECK(span.links_.size() == 1);
  }

  // Nothing of the eval's content: not a case name, an input, a note, the file or its folder.
  auto       everything = std::string{};
  auto const add        = [&](otel::attributes const& attributes) {
    for (auto const& each : attributes) {
      everything += each.key_ + "=" + std::visit([](auto const& value) { return std::format("{}", value); }, each.value_) + "\n";
    }
  };
  for (auto const& span : seen->spans_) {
    everything += span.name_ + "\n";
    add(span.attributes_);
  }
  for (auto const& point : seen->points_) {
    everything += point.name_ + "\n";
    add(point.attributes_);
  }
  // The logs exported are checked the same way: their body and their fields. The eval's runtime exports some, so the check
  // is not over nothing.
  CHECK_FALSE(seen->logs_.empty());
  for (auto const& record : seen->logs_) {
    everything += record.body_ + "\n";
    add(record.attributes_);
  }
  for (auto const forbidden :
       {"PLANTED-NOTE", "PLANTED-TAG", "PLANTED-JUDGE", "first", "second", "third", "teal", "main_eval", "ask/main", "Colour"}) {
    INFO(forbidden);
    CHECK_FALSE(everything.contains(forbidden));
  }
}

// The three evals that ship with the repository pass replayed, with no login, no key and no model
// CLI. Each is copied to a scratch tree as it is checked in, with its recordings from a live run on the real models; only
// the read-and-answer fixture needs a `.git` made, as its header says.
TEST_CASE("the shipped evals pass replayed with no login, no key and no model", "[eval][shipped]") {
  auto const tree     = space{};
  auto const approved = typed{"yes"};
  auto const copy     = [&](fs::path const& from, std::string_view to) {
    fs::create_directories(tree.path(to).parent_path());
    fs::copy(from, tree.path(to), fs::copy_options::recursive);
  };
  fs::create_directories(tree.path("lua"));
  fs::copy_file(fs::path{CENTURION_LUA} / "turn_eval.lua", tree.path("lua/turn_eval.lua"));
  copy(fs::path{CENTURION_LUA} / "testdata", "lua/testdata");
  copy(fs::path{CENTURION_EXAMPLES} / "read-and-answer", "examples/read-and-answer");
  copy(fs::path{CENTURION_EXAMPLES} / "diff-summary", "examples/diff-summary");
  REQUIRE(std::system(
              ("git init -q -b main '" + tree.path("examples/read-and-answer/testdata/main_eval/repo").string() + "'").c_str()) ==
          0);

  // The model CLIs are out of reach, as on a machine with no login: a replay starts none.
  auto const no_claude = environment{"CENTURION_CLAUDE", "/nonexistent/claude"};
  auto const no_codex  = environment{"CENTURION_CODEX", "/nonexistent/codex"};

  struct shipped {
    std::string_view package_;
    std::string_view name_;
    int              cases_;
    int              turns_;
  };
  constexpr auto evals =
      std::array{shipped{"lua", "lua/turn", 6, 6}, shipped{"examples/read-and-answer", "examples/read-and-answer/main", 2, 4},
                 shipped{"examples/diff-summary", "examples/diff-summary/main", 3, 6}};
  for (auto const& each : evals) {
    SECTION(std::string{each.name_}) {
      auto const result = tree.eval({"--out", "out", std::string{each.package_}});
      INFO(result.out_ << result.err_);
      CHECK(result.code_ == 0);
      auto const report = reported(tree, "out");
      CHECK(text_at(report, "/mode") == "replay");
      CHECK(text_at(report, "/evals/0/name") == each.name_);
      CHECK(number_at(report, "/totals/passed") == each.cases_);
      CHECK(number_at(report, "/totals/failed") == 0);
      CHECK(number_at(report, "/totals/errors") == 0);
      CHECK(number_at(report, "/totals/skipped") == 0);
      CHECK(number_at(report, "/evals/0/metrics/calls") == 0);
      CHECK(number_at(report, "/evals/0/metrics/replayed_calls") == each.turns_);
      CHECK(number_at(report, "/spent_usd") == 0);
    }
  }
  SECTION("all of them in one command") {
    auto const result = tree.eval({"--out", "out", "./..."});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 0);
    auto const report = reported(tree, "out");
    CHECK(size_at(report, "/evals") == 3);
    CHECK(number_at(report, "/totals/passed") == 11);
    CHECK(number_at(report, "/totals/failed") == 0);
    CHECK(number_at(report, "/totals/errors") == 0);
  }
  CHECK(tree.daemon_untouched());
}

/// The eval the report tests share: a check that holds, a check that does not for the second case, and a score under its
/// threshold for the same case. Its checks and scorer are named so that the report's order, checks before scorers and each by
/// name, shows.
constexpr auto report_eval = std::string_view{R"lua(
local eval = { checks = {}, scorers = {} }

eval.cases = {
  { name = "right", input = { n = 2 }, expect = 4 },
  { name = "wrong", input = { n = 3 }, expect = 7 },
}

-- This note is never shown: the check holds in both cases but the second, where `exact` fails first by name.
function eval.checks.positive(case, output)
  return output.doubled > 0, "the note of a check that held"
end

function eval.checks.exact(case, output)
  return output.doubled == case.expect, "wanted " .. case.expect
end

function eval.scorers.near(case, output)
  return math.min(output.doubled, case.expect) / math.max(output.doubled, case.expect), "off by " .. math.abs(output.doubled - case.expect)
end
eval.thresholds = { near = 0.9 }

return eval
)lua"};

/// A report with the one figure that changes from run to run, the time, replaced.
auto without_time(std::string text) -> std::string {
  return std::regex_replace(text, std::regex{"   [0-9.]+(ms|s|m[0-9]{2}s)   "}, "   <time>   ");
}

TEST_CASE("a check passes or fails and a scorer scores: the wrong type is refused in words, and a name is used once",
          "[eval][checks]") {
  auto const tree = space{};

  SECTION("a check and a scorer together, each kind in the report as it was") {
    write_double(tree, "both", report_eval);
    auto const result = tree.eval({"--out", "out", "both"});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    auto const report = reported(tree, "out");
    CHECK(size_at(report, "/evals/0/cases/1/scores") == 3);
    // The checks run first, each kind by name.
    CHECK(text_at(report, "/evals/0/cases/1/scores/0/name") == "exact");
    CHECK(text_at(report, "/evals/0/cases/1/scores/0/kind") == "pass");
    CHECK(text_at(report, "/evals/0/cases/1/scores/0/passed") == "false");
    CHECK(text_at(report, "/evals/0/cases/1/scores/1/name") == "positive");
    CHECK(text_at(report, "/evals/0/cases/1/scores/2/name") == "near");
    CHECK(text_at(report, "/evals/0/cases/1/scores/2/kind") == "score");
    CHECK(number_at(report, "/evals/0/cases/1/scores/2/threshold") == 0.9);
  }
  SECTION("a scorer alone, or a check alone, is an eval") {
    write_double(tree, "scored",
                 R"lua(return { cases = {{ name = "a", input = { n = 1 } }}, scorers = { x = function() return 0.5 end } })lua");
    CHECK(tree.eval({"--out", "out", "scored"}).code_ == 0);
    write_double(tree, "checked",
                 R"lua(return { cases = {{ name = "a", input = { n = 1 } }}, checks = { x = function() return true end } })lua");
    CHECK(tree.eval({"--out", "out2", "checked"}).code_ == 0);
  }
  SECTION("a check that returns a number is an error that sends the author to scorers") {
    write_double(tree, "number",
                 R"lua(return { cases = {{ name = "a", input = { n = 1 } }}, checks = { x = function() return 0.5 end } })lua");
    auto const result = tree.eval({"--out", "out", "number"});
    CHECK(result.code_ == 1);
    auto const report = reported(tree, "out");
    CHECK(text_at(report, "/evals/0/cases/0/verdict") == "error");
    CHECK(text_at(report, "/evals/0/cases/0/note").contains("scores belong in `scorers`"));
    CHECK(result.out_.contains("scores belong in `scorers`"));
  }
  SECTION("a scorer that returns a boolean is an error that sends the author to checks") {
    write_double(tree, "boolean",
                 R"lua(return { cases = {{ name = "a", input = { n = 1 } }}, scorers = { x = function() return true end } })lua");
    auto const result = tree.eval({"--out", "out", "boolean"});
    CHECK(result.code_ == 1);
    auto const report = reported(tree, "out");
    CHECK(text_at(report, "/evals/0/cases/0/verdict") == "error");
    CHECK(text_at(report, "/evals/0/cases/0/note").contains("pass or fail belongs in `checks`"));
  }
  SECTION("a name is used once across both, thresholds name scorers, and an eval has something to run") {
    write_double(
        tree, "twice",
        R"lua(return { cases = {{ name = "a", input = { n = 1 } }}, checks = { x = function() return true end }, scorers = { x = function() return 1 end } })lua");
    auto const twice = tree.eval({"--out", "out", "twice"});
    CHECK(twice.code_ == 2);
    CHECK(twice.err_.contains("both a check and a scorer"));
    write_double(
        tree, "limit",
        R"lua(return { cases = {{ name = "a", input = { n = 1 } }}, checks = { x = function() return true end }, thresholds = { x = 0.5 } })lua");
    auto const limit = tree.eval({"--out", "out", "limit"});
    CHECK(limit.code_ == 2);
    CHECK(limit.err_.contains("thresholds name scorers"));
    write_double(tree, "nothing", R"lua(return { cases = {{ name = "a", input = { n = 1 } }} })lua");
    auto const nothing = tree.eval({"--out", "out", "nothing"});
    CHECK(nothing.code_ == 2);
    CHECK(nothing.err_.contains("at least one check or scorer"));
  }
  SECTION("32 checks and scorers together, and not one more") {
    auto const many = [](int checks, int scorers) {
      return std::format(R"lua(
local checks, scorers = {{}}, {{}}
for index = 1, {} do checks["check_" .. index] = function() return true end end
for index = 1, {} do scorers["scorer_" .. index] = function() return 1 end end
return {{ cases = {{{{ name = "a", input = {{ n = 1 }} }}}}, checks = checks, scorers = scorers }}
)lua",
                         checks, scorers);
    };
    write_double(tree, "full", many(20, 12));
    CHECK(tree.eval({"--out", "out", "full"}).code_ == 0);
    write_double(tree, "over", many(20, 13));
    auto const over = tree.eval({"--out", "out2", "over"});
    CHECK(over.code_ == 2);
    CHECK(over.err_.contains("at most 32"));
  }
  SECTION("the regex table is there for a check to use") {
    write_double(tree, "pattern",
                 R"lua(return { cases = {{ name = "a", input = { n = 21 } }}, checks = {
  digits = function(case, output) return regex.find(tostring(output.doubled), "^4[0-9]$") ~= nil, "42 has two digits" end,
  plain = function(case, output) return regex.find("a.b", regex.escape(".")) ~= nil end,
} })lua");
    auto const result = tree.eval({"--out", "out", "pattern"});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 0);
  }
  CHECK(tree.daemon_untouched());
}

TEST_CASE("the text report is one line for each case and the notes of what went wrong, and matches its saved output",
          "[eval][report]") {
  auto const tree = space{};
  write_double(tree, "brief", report_eval);

  SECTION("the default report") {
    auto const result = tree.eval({"--out", "out", "brief"});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    CHECK(without_time(result.out_) == read(fs::path{CENTURION_EVAL_REPORTS} / "default.txt"));
  }
  SECTION("--verbose lists every check and score, the run ids and the report's path") {
    auto const result = tree.eval({"--verbose", "--out", "out", "brief"});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    auto const report = reported(tree, "out");
    auto       text   = result.out_;
    // The ids differ from run to run: name each by what it is, then compare with the saved output.
    for (auto const& [pointer, name] :
         {std::pair{"/evals/0/root_run_id", "<root>"}, std::pair{"/evals/0/cases/0/run_id", "<run-1>"},
          std::pair{"/evals/0/cases/1/run_id", "<run-2>"}, std::pair{"/out", "<out>"}}) {
      auto const value = text_at(report, pointer);
      for (auto at = text.find(value); at != std::string::npos; at = text.find(value, at + std::string_view{name}.size())) {
        text.replace(at, value.size(), name);
      }
    }
    CHECK(without_time(text) == read(fs::path{CENTURION_EVAL_REPORTS} / "verbose.txt"));
  }
  SECTION("--json is the same report whatever --verbose says") {
    auto const plain   = tree.eval({"--out", "out", "brief"}, true);
    auto const verbose = tree.eval({"--verbose", "--out", "out2", "brief"}, true);
    CHECK(text_at(parse(plain.out_), "/evals/0/cases/1/scores/0/name") ==
          text_at(parse(verbose.out_), "/evals/0/cases/1/scores/0/name"));
    CHECK(text_at(parse(plain.out_), "/format") == "centurion.eval.v1");
  }
  SECTION("the model-call figures come with a model call, and only then") {
    write_ask(tree);
    auto const live = tree.eval({"--live", "--update", "--max-usd", "1", "--out", "live", "ask"});
    CHECK(live.code_ == 0);
    auto const replayed = tree.eval({"--out", "replayed", "ask"});
    INFO(replayed.out_ << replayed.err_);
    CHECK(replayed.code_ == 0);
    CHECK(replayed.out_.contains("  model calls: 0 real, 3 replayed; latency p50"));
    CHECK(replayed.out_.contains("  tokens: in "));
  }
  CHECK(tree.daemon_untouched());
}

TEST_CASE("a reader of centurion.eval.v1 written before checks existed still reads --json", "[eval][report][compat]") {
  auto const tree = space{};
  write_double(tree, "brief", report_eval);
  auto const result = tree.eval({"--out", "out", "brief"}, true);
  INFO(result.out_ << result.err_);
  auto const report = parse(result.out_);

  // Every field the report had, with the kind of value it had: a reader that took one of these before reads it now.
  auto const kind_of = [&](std::string_view pointer) -> std::string {
    auto const value = report.root().at_pointer(pointer);
    INFO(pointer);
    REQUIRE(value.has_value());
    switch (value->type()) {
    case json::value_type::object:
      return "object";
    case json::value_type::array:
      return "array";
    case json::value_type::string:
      return "string";
    case json::value_type::boolean:
      return "boolean";
    case json::value_type::null:
      return "null";
    default:
      return "number";
    }
  };
  using fields      = std::vector<std::pair<std::string_view, std::string_view>>;
  auto const expect = [&](fields const& list) {
    for (auto const& [pointer, kind] : list) {
      CHECK(kind_of(pointer) == kind);
    }
  };
  expect({{"/format", "string"},
          {"/mode", "string"},
          {"/models", "object"},
          {"/out", "string"},
          {"/ceiling_usd", "null"},
          {"/estimate_usd", "null"},
          {"/spent_usd", "number"},
          {"/overrun_usd", "number"},
          {"/totals/evals", "number"},
          {"/totals/cases", "number"},
          {"/totals/passed", "number"},
          {"/totals/failed", "number"},
          {"/totals/errors", "number"},
          {"/totals/skipped", "number"},
          {"/evals", "array"},
          {"/exit", "number"}});
  expect({{"/evals/0/name", "string"},
          {"/evals/0/file", "string"},
          {"/evals/0/directory", "string"},
          {"/evals/0/root_run_id", "string"},
          {"/evals/0/status", "string"},
          {"/evals/0/error", "null"},
          {"/evals/0/eval_sha256", "string"},
          {"/evals/0/case_files", "object"},
          {"/evals/0/recordings/sha256", "null"},
          {"/evals/0/recordings/written", "null"},
          {"/evals/0/recordings/note", "null"},
          {"/evals/0/counts/total", "number"},
          {"/evals/0/counts/passed", "number"},
          {"/evals/0/counts/failed", "number"},
          {"/evals/0/counts/errors", "number"},
          {"/evals/0/counts/skipped", "number"},
          {"/evals/0/spent_usd", "number"},
          {"/evals/0/ceiling_usd", "null"},
          {"/evals/0/overrun_usd", "number"},
          {"/evals/0/estimate_usd", "null"},
          {"/evals/0/metrics/calls", "number"},
          {"/evals/0/metrics/replayed_calls", "number"},
          {"/evals/0/metrics/tokens", "object"},
          {"/evals/0/metrics/cost_usd", "number"},
          {"/evals/0/metrics/latency_ms", "object"},
          {"/evals/0/cases", "array"}});
  // A case: its name, verdict, run, note and scores. The pass outcomes are a check's, and the score is a scorer's.
  expect({{"/evals/0/cases/1/name", "string"},
          {"/evals/0/cases/1/verdict", "string"},
          {"/evals/0/cases/1/run_id", "string"},
          {"/evals/0/cases/1/note", "null"},
          {"/evals/0/cases/1/scores", "array"},
          {"/evals/0/cases/1/scores/0/name", "string"},
          {"/evals/0/cases/1/scores/0/kind", "string"},
          {"/evals/0/cases/1/scores/0/passed", "boolean"},
          {"/evals/0/cases/1/scores/0/met", "boolean"},
          {"/evals/0/cases/1/scores/0/note", "string"},
          {"/evals/0/cases/1/scores/2/name", "string"},
          {"/evals/0/cases/1/scores/2/kind", "string"},
          {"/evals/0/cases/1/scores/2/score", "number"},
          {"/evals/0/cases/1/scores/2/threshold", "number"},
          {"/evals/0/cases/1/scores/2/met", "boolean"},
          {"/evals/0/cases/1/scores/2/note", "string"}});
  CHECK(text_at(report, "/evals/0/cases/1/scores/0/kind") == "pass");
  CHECK(text_at(report, "/evals/0/cases/1/scores/2/kind") == "score");
  CHECK(result.out_ == read(tree.path("out") / "report.json"));
}

TEST_CASE("eval --new writes an eval beside the bundle that loads, whose example check fails with a message to replace it",
          "[eval][new]") {
  auto const tree = space{};

  SECTION("the file is named after the entry, has the sections, and the bundle's required input") {
    write_double(tree, "doubling", std::string{"return { }"});
    fs::remove(tree.path("doubling/main_eval.lua"));
    auto const made = tree.eval({"--new", "doubling"});
    INFO(made.out_ << made.err_);
    CHECK(made.code_ == 0);
    CHECK(made.out_.contains("doubling/main_eval.lua"));
    auto const text = read(tree.path("doubling/main_eval.lua"));
    CHECK(text.contains("-- Eval: the double-it bundle."));
    CHECK(text.contains("-- GRANTS: the bundle's, unless named here."));
    CHECK(text.contains("-- CASES"));
    CHECK(text.contains("-- CHECKS"));
    CHECK(text.contains("{ name = \"example\", input = { n = 0 } }"));
    CHECK(text.contains("function eval.checks.replace_me(case, output)"));

    // It loads, and its example check fails with the message.
    auto const ran = tree.eval({"--out", "out", "doubling"});
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ == 1);
    CHECK(ran.out_.contains("✗ replace_me   replace this example check with one that tests the bundle's output"));
    auto const report = reported(tree, "out");
    CHECK(text_at(report, "/evals/0/cases/0/verdict") == "fail");
    CHECK(text_at(report, "/evals/0/cases/0/scores/0/note") ==
          "replace this example check with one that tests the bundle's output");
  }
  SECTION("a contract with no required field gets an empty object, and the file loads") {
    tree.write(
        "bare/bundle.json",
        R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"needs":[],"name":"bare","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v11",)"
        R"("input_contract":{"schema_version":1,"additional_properties":false,"required":{}},"authorized_principals":["local"]})");
    tree.write("bare/main.lua", R"lua(return workflow.complete(json.encode({ ok = true })))lua");
    CHECK(tree.eval({"--new", "bare"}).code_ == 0);
    CHECK(read(tree.path("bare/main_eval.lua")).contains("input = json.object({}) }"));
    auto const ran = tree.eval({"--out", "out", "bare"});
    INFO(ran.out_ << ran.err_);
    CHECK(text_at(reported(tree, "out"), "/evals/0/cases/0/verdict") == "fail");
  }
  SECTION("each kind of required input gets a value of its type, and the file loads") {
    tree.write(
        "kinds/bundle.json",
        R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"needs":[],"name":"kinds","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v11",)"
        R"("input_contract":{"schema_version":1,"additional_properties":true,"required":{"a":"string","b":"number","c":"boolean","d":"object","e":"array","end":"any"}},)"
        R"("authorized_principals":["local"]})");
    tree.write("kinds/main.lua", R"lua(return workflow.complete(json.encode({ ok = true })))lua");
    CHECK(tree.eval({"--new", "kinds"}).code_ == 0);
    auto const text = read(tree.path("kinds/main_eval.lua"));
    CHECK(text.contains(
        R"(input = { a = "example", b = 0, c = false, d = json.object({}), e = json.array({}), ["end"] = "example" })"));
    auto const ran = tree.eval({"--out", "out", "kinds"});
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ == 1);
    CHECK(text_at(reported(tree, "out"), "/evals/0/cases/0/verdict") == "fail");
  }
  SECTION("a file that is there is never overwritten") {
    write_double(tree, "doubling", doubling_eval);
    auto const before = read(tree.path("doubling/main_eval.lua"));
    auto const again  = tree.eval({"--new", "doubling"});
    CHECK(again.code_ == 2);
    CHECK(again.err_.contains("exists already"));
    CHECK(read(tree.path("doubling/main_eval.lua")) == before);
  }
  SECTION("a folder with no bundle, or none at all, is refused and nothing is written") {
    tree.write("empty/notes.txt", "x");
    auto const empty = tree.eval({"--new", "empty"});
    CHECK(empty.code_ == 2);
    CHECK(empty.err_.contains("holds no bundle"));
    CHECK_FALSE(fs::exists(tree.path("empty/main_eval.lua")));
    CHECK(tree.eval({"--new", "nowhere"}).code_ == 2);
    CHECK_FALSE(fs::exists(tree.path("nowhere")));
  }
  SECTION("it takes no other option and no package") {
    write_double(tree, "doubling", std::string{"return { }"});
    fs::remove(tree.path("doubling/main_eval.lua"));
    CHECK(tree.eval({"--new", "doubling", "--live"}).code_ == 2);
    CHECK(tree.eval({"--new", "doubling", "--verbose"}).code_ == 2);
    CHECK(tree.eval({"--new", "doubling", "doubling"}).code_ == 2);
    CHECK_FALSE(fs::exists(tree.path("doubling/main_eval.lua")));
  }
  CHECK(tree.daemon_untouched());
}

TEST_CASE("an eval passes a bundle whose rule is a step of its own, with no model", "[eval][run][bundle_step]") {
  auto const tree     = space{};
  auto       manifest = std::string{double_manifest};
  auto const from     = std::string_view{R"("engine_version":"lua-5.5-v11",)"};
  manifest.replace(manifest.find(from), from.size(),
                   R"("engine_version":"lua-5.5-v15","activities":[{"name":"rank","module":"steps.rank",)"
                   R"("surface":"lua-5.5-activity-v2"}],)");
  tree.write("ranked/bundle.json", manifest);
  tree.write("ranked/main.lua", R"lua(return workflow.complete(workflow.activity("rank", "rank", workflow.input())))lua");
  tree.write("ranked/steps/rank.lua", "return { doubled = input.n * 2 }");
  tree.write("ranked/main_eval.lua", doubling_eval);
  auto const result = tree.eval({"--out", "out", "ranked"});
  INFO(result.out_ << result.err_);
  CHECK(result.code_ == 0);
  CHECK(result.out_.contains("2 passed, 0 failed"));
  CHECK_FALSE(result.out_.contains("model calls"));
  CHECK(tree.daemon_untouched());
}
