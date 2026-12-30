// The list of tool changes and the check that reads a workflow's text against it.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.host.tool_changes;

namespace {

namespace changes = centurion::host::tool_changes;
namespace fs      = std::filesystem;

// A list that says `centurion.agent@1` is removed, with the built-in table of the library.
auto removed(std::string_view tool, std::string_view kind = "activity") -> changes::change_list {
  auto const built = changes::built_in();
  REQUIRE(built.has_value());
  auto const text = std::format(
      R"({{"schema_version":1,"entries":[{{"tool":"{}","kind":"{}","change":"removed","in":"9.0.0","must_change":true,"what":"gone"}}]}})",
      tool, kind);
  auto list = changes::parse_list(text, &*built);
  REQUIRE(list.has_value());
  return *list;
}

auto judged(changes::change_list const& list, std::string_view lua, std::string_view manifest = "{}")
    -> std::vector<changes::finding> {
  auto const files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = std::string{lua}}};
  auto const read  = changes::read_uses(manifest, files, list);
  REQUIRE(read.has_value());
  return changes::judge(*read, list, "9.0.0");
}

auto says(std::vector<changes::finding> const& found) -> std::string {
  auto out = std::string{};
  for (auto const& each : found) {
    out += std::format("{}{}", out.empty() ? "" : " ", each.finding_);
  }
  return out.empty() ? "fine" : out;
}

constexpr auto head = std::string_view{"local wf = require(\"centurion.workflow\")\n"};

auto with_library(std::string_view rest) -> std::string {
  return std::string{head} + std::string{rest};
}

} // namespace

TEST_CASE("a tool named in a manifest or in a string of the Lua is a use", "[tool_changes]") {
  auto const list = removed("centurion.agent@1");
  CHECK(says(judged(list, R"(workflow.activity("a", "centurion.agent@1", "{}"))")) == "must_change");
  CHECK(says(judged(list, "local x = [[centurion.agent@1]]")) == "must_change");
  CHECK(says(judged(list, "local x = 'centurion.agent\\0641'")) == "must_change");
  auto const found = judged(list, "\n\nlocal x = \"centurion.agent@1\"");
  REQUIRE(found.size() == 1);
  CHECK(found[0].where_ == "main.lua:3");
  CHECK(found[0].before_ == "9.0.0");
  CHECK(found[0].stops_);
  CHECK(says(judged(removed("agent.run", "capability"), "", R"({"needs":[{"capability":"agent.run"}]})")) == "must_change");
  CHECK(says(judged(removed("agent.run", "capability"), "", R"({"grants":[{"capability":"agent.run"}]})")) == "must_change");
  CHECK(says(judged(removed("lua-5.5-v7", "surface"), "", R"({"engine_version":"lua-5.5-v7"})")) == "must_change");
  CHECK(says(judged(removed("manifest@1", "manifest"), "", R"({"schema_version":1})")) == "must_change");
  CHECK(says(judged(removed("c@1", "bundle"), "", R"({"children":["c@1"]})")) == "must_change");
}

TEST_CASE("a name in a comment, a longer string or another field of the manifest is not a use", "[tool_changes]") {
  auto const list = removed("centurion.agent@1");
  CHECK(says(judged(list, "-- \"centurion.agent@1\"\nlocal y = 2 -- was 'centurion.agent@1'")) == "fine");
  CHECK(
      says(judged(list, "-- centurion.agent@1\n--[[ \"centurion.agent@1\" ]]\n--[==[\n'centurion.agent@1' ]==]\nlocal x = 1")) ==
      "fine");
  CHECK(says(judged(list, R"(local x = "it used to call centurion.agent@1")")) == "fine");
  CHECK(says(judged(list, R"(local x = "centurion.agent@10")")) == "fine");
  CHECK(says(judged(list, "",
                    R"({"purpose":"centurion.agent@1","requires":["centurion.agent@1"],"options":{"x":"centurion.agent@1"}})")) ==
        "fine");
}

TEST_CASE("the tools behind a function of the library are uses of the workflow that calls it", "[tool_changes]") {
  auto const one = removed("centurion.agent@1");
  auto const two = removed("centurion.agent@2");
  auto const iso = removed("centurion.agent@3");
  CHECK(says(judged(two, with_library("wf.agent('p')"))) == "must_change");
  CHECK(says(judged(one, with_library("wf.agent('p')"))) == "fine");
  CHECK(says(judged(iso, with_library("wf.agent('p')"))) == "fine");
  CHECK(says(judged(iso, with_library("wf.agent('p', { isolation = 'worktree' })"))) == "must_change");
  CHECK(says(judged(two, with_library("wf.agent('p', { isolation = 'worktree' })"))) == "fine");
  CHECK(says(judged(two, with_library("local options = { model = 'm' }\nwf.agent('p', options)"))) == "must_change");
  CHECK(says(judged(one, with_library("return wf.run_child()"))) == "must_change");
  CHECK(says(judged(one, with_library("return wf.run_child(2)"))) == "fine");
  CHECK(says(judged(two, with_library("return wf.run_child(2)"))) == "must_change");
  CHECK(says(judged(two, "require('centurion.workflow').agent('p')")) == "must_change");
  CHECK(says(judged(two, "local w = require 'centurion.workflow'\nw.agent{}")) == "must_change");
  auto const read_file = removed("centurion.read_file@1");
  CHECK(says(judged(read_file, with_library("wf.tool_loop({ tools = { wf.tools.read_file } })"))) == "must_change");
  auto const child = removed("centurion-agent-call@5", "bundle");
  CHECK(says(judged(child, with_library("wf.parallel({ function() return 'a', { model = 'm' } end })"))) == "must_change");
  CHECK(says(judged(removed("centurion-agent-call@6", "bundle"),
                    with_library("wf.parallel({ function() return 'a', { model = 'm' } end })"))) == "fine");
  CHECK(says(judged(removed("centurion-agent-call@6", "bundle"),
                    with_library("wf.parallel({ function() return 'a', { isolation = 'worktree' } end })"))) == "must_change");
}

TEST_CASE("what is put together at run time is never fine", "[tool_changes]") {
  auto const one = removed("centurion.agent@1");
  CHECK(says(judged(one, R"(workflow.activity("a", "centurion.agent@" .. v, "{}"))")) == "cannot_tell");
  CHECK(says(judged(one, "workflow.try_activity('a', name, '{}')")) == "cannot_tell");
  CHECK(says(judged(one, "local call = workflow.activity")) == "cannot_tell");
  CHECK(says(judged(one, "local w = workflow")) == "cannot_tell");
  CHECK(says(judged(one, with_library("helper(wf)"))) == "cannot_tell");
  CHECK(says(judged(one, with_library("local run = wf['run_child']"))) == "cannot_tell");
  CHECK(says(judged(one, with_library("return wf"))) == "cannot_tell");
  CHECK(says(judged(one, "local m = require(name)")) == "cannot_tell");
  CHECK(says(judged(one, with_library("return wf.run_child(input.version)"))) == "cannot_tell");
  CHECK(says(judged(one, with_library("wf.tool_loop({ tools = { wf.tool({ activity = input.name }) } })"))) == "cannot_tell");
  auto const iso = removed("centurion.agent@3");
  CHECK(says(judged(iso, with_library("wf.agent('p', input.options)"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("local o = {}\no.isolation = input.i\nwf.agent('p', o)"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("local o = {}\no[input.k] = 'worktree'\nwf.agent('p', o)"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("local o = {}\nlocal function f(o) wf.agent('p', o) end"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("local call = wf.agent\ncall('p')"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("wf.parallel({ function() return 'a', input.options end })"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("wf.parallel(input.thunks)"))) == "cannot_tell");
  CHECK(says(judged(removed("b@1", "bundle"), "workflow.child('k', ref, '{}')")) == "cannot_tell");
  CHECK(says(judged(removed("b@1", "bundle"), "workflow.children('k', spec)")) == "cannot_tell");
  CHECK(says(judged(removed("b@1", "bundle"), "workflow.children('k', { workflow = ref, items = {} })")) == "cannot_tell");
  CHECK(says(judged(removed("b@1", "bundle"), "", R"({"children":["b"]})")) == "cannot_tell");
  // Nothing listed could be what is called, so there is nothing it has to say.
  CHECK(says(judged(removed("manifest@1", "manifest"), "workflow.activity('a', name, '{}')")) == "fine");
  // A name held in a local of one string is read.
  CHECK(says(judged(one, "local name = 'centurion.check@1'\nworkflow.activity('a', name, '{}')")) == "fine");
}

TEST_CASE("an entry says how a workflow stands: announced, listed already or able to use a new tool", "[tool_changes]") {
  auto const list = changes::parse_list(R"({"schema_version":1,"entries":[
    {"tool":"a@1","kind":"activity","change":"announced","in":"9.1.0","announced_in":"9.0.0","must_change":true,"what":"goes"},
    {"tool":"wf.parallel","kind":"library","change":"changed","in":"9.0.0","unless_listed":["c@5"],"must_change":true,"what":"list"},
    {"tool":"d@1","kind":"activity","change":"changed","in":"9.0.0","must_change":false,"what":"same"},
    {"tool":"e@2","kind":"activity","change":"added","in":"9.0.0","instead_of":["e@1"],"must_change":false,"what":"better"}]})");
  REQUIRE(list.has_value());
  auto const announced = judged(*list, "local x = 'a@1'");
  REQUIRE(says(announced) == "must_change");
  CHECK_FALSE(announced[0].stops_);
  CHECK(announced[0].before_ == "9.1.0");
  CHECK(says(judged(*list, with_library("wf.parallel({})"))) == "must_change");
  CHECK(says(judged(*list, with_library("wf.parallel({})"), R"({"children":["c@5"]})")) == "fine");
  CHECK(says(judged(*list, "local x = 'd@1'")) == "fine");
  CHECK(says(judged(*list, "local x = 'e@1'")) == "could_use");
  CHECK(says(judged(*list, "local x, y = 'e@1', 'e@2'")) == "fine");
}

TEST_CASE("a list that does not follow its form is refused", "[tool_changes]") {
  CHECK(changes::built_in().has_value());
  for (
      auto const* text :
      {"", "{}", R"({"schema_version":1,"entries":[{"tool":"a"}]})",
       R"({"schema_version":1,"entries":[{"tool":"a","kind":"thing","change":"removed","in":"1","must_change":true,"what":"w"}]})",
       R"({"schema_version":1,"entries":[{"tool":"a","kind":"activity","change":"gone","in":"1","must_change":true,"what":"w"}]})",
       R"({"schema_version":1,"entries":[],"library":{"agent":[{"tool":"a","argument":1}]}})"}) {
    CHECK_FALSE(changes::parse_list(text).has_value());
  }
  CHECK(changes::reached("0.5.0", "0.5.0"));
  CHECK(changes::reached("0.9.0", "0.10.0"));
  CHECK_FALSE(changes::reached("0.10.0", "0.9.0"));
}

TEST_CASE("a bundle is read without its evals and test data", "[tool_changes]") {
  auto const root  = fs::temp_directory_path() /
                     std::format("centurion-changes-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  auto const write = [&](std::string_view file, std::string_view text) {
    fs::create_directories((root / file).parent_path());
    std::ofstream{root / file} << text;
  };
  write("one/bundle.json", R"({"name":"one","version":3})");
  write("one/main.lua", "");
  write("one/lib/more.lua", "");
  write("one/main_eval.lua", "");
  write("one/testdata/repo/x.lua", "");
  auto const folders = changes::bundle_folders(root);
  REQUIRE(folders.has_value());
  REQUIRE(folders->size() == 1);
  auto const read = changes::read_bundle(folders->front());
  REQUIRE(read.has_value());
  CHECK(read->name_ == "one");
  CHECK(read->version_ == 3);
  REQUIRE(read->files_.size() == 2);
  CHECK(read->files_[0].path_ == "lib/more.lua");
  CHECK(read->files_[1].path_ == "main.lua");
  CHECK_FALSE(changes::bundle_folders(root / "one" / "lib").has_value());
  CHECK_FALSE(changes::bundle_folders(root / "nowhere").has_value());
  auto ignored = std::error_code{};
  fs::remove_all(root, ignored);
}
