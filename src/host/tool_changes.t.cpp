// The list of tool changes and the check that reads a workflow's text against it.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.json;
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

// A manifest a workflow can be installed with; @p more adds or replaces fields, as `"children":[]`.
auto manifest_of(std::string_view more = "") -> std::string {
  auto out = std::string{R"({"name":"x","version":1,"entry":"main.lua")"};
  if (!more.contains("\"schema_version\"")) {
    out += R"(,"schema_version":2)";
  }
  if (!more.contains("\"engine_version\"")) {
    out += R"(,"engine_version":"lua-5.5-v12")";
  }
  return out + (more.empty() ? "" : ",") + std::string{more} + "}";
}

auto judged(changes::change_list const& list, std::string_view lua, std::string_view more = "") -> std::vector<changes::finding> {
  auto const files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = std::string{lua}}};
  auto const read  = changes::read_uses(manifest_of(more), files, list);
  INFO(lua);
  REQUIRE(read.has_value());
  return changes::judge(*read, list, "9.0.0");
}

// What a bundle of these files is said to be, or "unread".
auto of_files(changes::change_list const& list, std::vector<changes::lua_file> const& files, std::string_view manifest)
    -> std::string;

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

auto of_files(changes::change_list const& list, std::vector<changes::lua_file> const& files, std::string_view manifest)
    -> std::string {
  auto const read = changes::read_uses(manifest, files, list);
  return read ? says(changes::judge(*read, list, "9.0.0")) : std::string{"unread"};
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
  CHECK(says(judged(removed("agent.run", "capability"), "", R"("needs":[{"capability":"agent.run"}])")) == "must_change");
  CHECK(says(judged(removed("agent.run", "capability"), "", R"("schema_version":1,"grants":[{"capability":"agent.run"}])")) ==
        "must_change");
  CHECK(says(judged(removed("lua-5.5-v7", "surface"), "", R"("engine_version":"lua-5.5-v7")")) == "must_change");
  CHECK(says(judged(removed("manifest@1", "manifest"), "", R"("schema_version":1)")) == "must_change");
  CHECK(says(judged(removed("c@1", "bundle"), "", R"("children":["c@1"])")) == "must_change");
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
                    R"("purpose":"centurion.agent@1","requires":["centurion.agent@1"],"options":{"x":"centurion.agent@1"})")) ==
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
  CHECK(says(judged(two, "require('centurion.workflow').agent('p')")) == "cannot_tell");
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
  CHECK(says(judged(removed("b@1", "bundle"), "", R"("children":["b"])")) == "cannot_tell");
  // No listed tool could be what is called, and it is still not fine.
  CHECK(says(judged(removed("manifest@1", "manifest"), "workflow.activity('a', name, '{}')")) == "cannot_tell");
  // A name held in a local of one string is read.
  CHECK(says(judged(one, "local name = 'centurion.check@1'\nworkflow.activity('a', name, '{}')")) == "fine");
}

TEST_CASE("a bundle with steps of its own is never fine while their files are not read", "[tool_changes]") {
  auto const list = removed("centurion.agent@1");
  auto const own  = std::string_view{
      R"("engine_version":"lua-5.5-v15","activities":[{"name":"rank","module":"steps.rank","surface":"lua-5.5-activity-v2"}])"};
  auto const found = judged(list, "local x = 1", own);
  REQUIRE(says(found) == "cannot_tell");
  CHECK(found[0].what_.contains("activities"));
  CHECK(says(judged(list, "local x = 1", R"("activities":[])")) == "fine");
}

TEST_CASE("an entry says how a workflow stands: announced, listed already or able to use a new tool", "[tool_changes]") {
  auto const built = changes::built_in();
  REQUIRE(built.has_value());
  auto const list = changes::parse_list(R"({"schema_version":1,"entries":[
    {"tool":"a@1","kind":"activity","change":"announced","in":"9.1.0","announced_in":"9.0.0","must_change":true,"what":"goes"},
    {"tool":"wf.parallel","kind":"library","change":"changed","in":"9.0.0","unless_listed":["centurion-agent-call@5","centurion-agent-call@6"],"must_change":true,"what":"list"},
    {"tool":"d@1","kind":"activity","change":"changed","in":"9.0.0","must_change":false,"what":"same"},
    {"tool":"e@2","kind":"activity","change":"added","in":"9.0.0","instead_of":["e@1"],"must_change":false,"what":"better"}]})",
                                        &*built);
  REQUIRE(list.has_value());
  auto const announced = judged(*list, "local x = 'a@1'");
  REQUIRE(says(announced) == "must_change");
  CHECK_FALSE(announced[0].stops_);
  CHECK(announced[0].before_ == "9.1.0");
  auto const one = with_library("wf.parallel({ function() return 'a' end })");
  CHECK(says(judged(*list, one)) == "must_change");
  CHECK(says(judged(*list, one, R"("children":["centurion-agent-call@5"])")) == "fine");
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

TEST_CASE("each workflow of the review that uses a removed tool is named or cannot be told", "[tool_changes]") {
  auto       in   = std::ifstream{fs::path{CENTURION_TOOL_CHANGES_DATA} / "uses.json"};
  auto const text = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  auto const all  = centurion::engine::json::document::parse(text);
  REQUIRE(all.has_value());
  auto const cases = all->root().get_array();
  REQUIRE(cases.has_value());
  auto users = 0;
  for (auto const each : *cases) {
    auto const of = [&](std::string_view key) {
      return std::string{
          each.at_key(key).and_then([](auto v) { return v.template get<std::string_view>(); }).value_or(std::string_view{})};
    };
    // One case requires a module of its own folder.
    auto files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = of("lua")}};
    if (of("lua").contains("require(\"mk\")")) {
      files.push_back({.path_ = "mk.lua", .text_ = "return function(p) return function() return p end end"});
    }
    auto const found = of_files(removed(of("tool"), of("kind")), files, manifest_of());
    INFO(of("name") << ": " << found);
    if (of("want") == "use") {
      ++users;
      CHECK((found.contains("must_change") || found.contains("cannot_tell")));
    } else if (of("want") == "no") {
      CHECK(found == "fine");
    } else {
      // A tool's name kept as data is taken for a use: more is named, never less.
      CHECK(found == "must_change");
    }
  }
  CHECK(users == 66);
}

TEST_CASE("a parallel needs the child it really starts", "[tool_changes]") {
  auto const built = changes::built_in();
  REQUIRE(built.has_value());
  auto const plain    = with_library("wf.parallel({ function() return 'a', { model = 'm' } end })");
  auto const isolated = with_library("wf.parallel({ function() return 'a', { isolation = 'worktree' } end })");
  auto const five     = R"("children":["centurion-agent-call@5"])";
  auto const six      = R"("children":["centurion-agent-call@6"])";
  CHECK(says(judged(*built, plain, five)) == "fine");
  CHECK(says(judged(*built, isolated, six)) == "fine");
  CHECK(says(judged(*built, plain, six)) == "must_change");
  CHECK(says(judged(*built, isolated, five)) == "must_change");
  CHECK(says(judged(*built, plain)) == "must_change");
  auto const both =
      with_library("wf.parallel({ function() return 'a' end, function() return 'b', { isolation = 'worktree' } end })");
  CHECK(says(judged(*built, both, R"("children":["centurion-agent-call@5","centurion-agent-call@6"])")) == "fine");
  CHECK(says(judged(*built, both, five)) == "must_change");
}

TEST_CASE("a name or an argument passed on in a form the check does not follow is never fine", "[tool_changes]") {
  // Nothing in this list concerns an activity: the answer is still not fine.
  auto const built = changes::built_in();
  REQUIRE(built.has_value());
  for (auto const* lua : {
           "local t = {}\nt.activity = 'centurion.agent@' .. v\nlocal wf = require('centurion.workflow')\nwf.tool(t)",
           "local wf = require('centurion.workflow')\nwf.tool(input.definition)",
           "local wf = require('centurion.workflow')\nwf.tool({ ['activity'] = name })",
           "workflow.activity('a', name, '{}')",
           "workflow.activity(table.unpack(input.call))",
           "local x = _G",
           "local x = _ENV.workflow",
           "load('return 1')()",
           "local f = require\nf('x')",
           "capability.call(input.name, {})",
           "workflow.children('k', { workflow = 'b@1', items = input.items })",
           "local items = {}\nfill(items)\nworkflow.children('k', { workflow = 'b@1', items = items })",
       }) {
    INFO(lua);
    CHECK(says(judged(*built, lua)).contains("cannot_tell"));
  }
}

TEST_CASE("what is missing, not read or of an unknown form is never fine", "[tool_changes]") {
  auto const list = removed("centurion.agent@2");
  auto const use  = std::string{"return workflow.activity('k', 'centurion.agent@2', '{}')"};
  auto const one  = [](std::string_view path, std::string text) {
    return std::vector<changes::lua_file>{{.path_ = std::string{path}, .text_ = std::move(text)}};
  };
  CHECK(of_files(list, one("main.lua", "return 1"), manifest_of()) == "fine");
  for (auto const* form : {R"("schema_version":3)", R"("schema_version":"2")", R"("schema_version":1.5)",
                           R"("schema_version":null)", R"("engine_version":"lua-9.9")", R"("needs":"agent.run")",
                           R"("needs":[{"capability":7}])", R"("children":{"a":1})", R"("children":[1])"}) {
    INFO(form);
    CHECK(of_files(list, one("main.lua", "return 1"), manifest_of(form)) == "unread");
  }
  CHECK(of_files(list, one("main.lua", "return 1"), R"({"name":"x","version":1,"entry":"main.lua"})") == "unread");
  CHECK(of_files(list, one("main.lua", "return 1"), manifest_of(R"("schema_version":2,"schema_version":1)")) == "unread");
  CHECK(of_files(list, {}, manifest_of()) == "unread");
  CHECK(of_files(list, one("other.lua", "return 1"), manifest_of()) == "unread");
  CHECK(of_files(list, one("main.lua", "this is ( not lua"), manifest_of()) == "unread");
  CHECK(of_files(list, one("main.lua", "x = \"unterminated\n"), manifest_of()) == "unread");
  CHECK(of_files(list, one("main.lua", "return require('gone')"), manifest_of()) == "unread");
  // The entry is what the manifest names, whatever it is called.
  auto const named = [](std::string_view entry) {
    return std::format(R"({{"schema_version":2,"name":"x","version":1,"engine_version":"lua-5.5-v12","entry":"{}"}})", entry);
  };
  CHECK(of_files(list, one("main.txt", use), named("main.txt")) == "must_change");
  CHECK(of_files(list, one("main_eval.lua", use), named("main_eval.lua")) == "must_change");
  CHECK(of_files(list, one("main.lua", "return 1"), named("../out.lua")) == "unread");
  // A module is read when the workflow requires it, wherever it lies, and only then.
  for (auto const& [module, path] : {std::pair{"helper_eval", "helper_eval.lua"}, {"testdata.h", "testdata/h.lua"}}) {
    auto const files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = std::format("return require('{}')", module)},
                                                      {.path_ = path, .text_ = use}};
    CHECK(of_files(list, files, manifest_of()) == "must_change");
    CHECK(of_files(list, {{.path_ = "main.lua", .text_ = "return 1"}, {.path_ = path, .text_ = use}}, manifest_of()) == "fine");
  }
  auto const global =
      std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = "W = require('centurion.workflow')\nrequire('b')"},
                                     {.path_ = "b.lua", .text_ = "return W.agent('p')"}};
  CHECK(of_files(list, global, manifest_of()).contains("cannot_tell"));
}

TEST_CASE("a large or deeply nested file ends the check of its workflow at once", "[tool_changes]") {
  auto const list  = removed("centurion.agent@3");
  auto const begun = std::chrono::steady_clock::now();
  auto const main  = [&](std::string text) {
    return of_files(list, {{.path_ = "main.lua", .text_ = std::move(text)}}, manifest_of());
  };
  auto table = std::string{"return {"};
  for (auto i = 0; i < 40'000; ++i) {
    table += std::format("k{}='v',", i);
  }
  CHECK(main(table + "}") == "fine");
  auto calls = std::string{head} + "local o = {}\n";
  for (auto i = 0; i < 20'000; ++i) {
    calls += "wf.agent('p', o)\n";
  }
  CHECK(main(calls) == "fine");
  auto nested = std::string{head};
  for (auto i = 0; i < 20'000; ++i) {
    nested += "wf.agent(";
  }
  CHECK(main(nested + std::string(20'000, ')')) == "unread");
  CHECK(main("return " + std::string(200'000, '(') + "1" + std::string(200'000, ')')) == "unread");
  CHECK(main(std::string((1U << 20U) + 1U, ' ')) == "unread");
  CHECK(std::chrono::steady_clock::now() - begun < std::chrono::seconds{30});
}

TEST_CASE("a bundle's folder is read whole, within limits", "[tool_changes]") {
  auto const root  = fs::temp_directory_path() /
                     std::format("centurion-changes-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  auto const write = [&](std::string_view file, std::string_view text) {
    fs::create_directories((root / file).parent_path());
    std::ofstream{root / file} << text;
  };
  write("one/bundle.json", R"({"name":"one","version":3,"entry":"main.txt"})");
  write("one/main.txt", "");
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
  auto paths = std::vector<std::string>{};
  for (auto const& file : read->files_) {
    paths.push_back(file.path_);
  }
  CHECK(paths == std::vector<std::string>{"lib/more.lua", "main.txt", "main_eval.lua", "testdata/repo/x.lua"});
  CHECK_FALSE(changes::bundle_folders(root / "one" / "lib").has_value());
  CHECK_FALSE(changes::bundle_folders(root / "nowhere").has_value());
  fs::resize_file(root / "one" / "lib" / "more.lua", 1U << 30U);
  auto const large = changes::read_bundle(folders->front());
  REQUIRE_FALSE(large.has_value());
  CHECK(large.error().contains("lib/more.lua"));
  CHECK(large.error().contains("larger than"));
  fs::resize_file(root / "one" / "lib" / "more.lua", 0);
  fs::create_symlink(root / "out.lua", root / "one" / "out.lua");
  write("out.lua", "");
  auto const linked = changes::read_bundle(folders->front());
  REQUIRE_FALSE(linked.has_value());
  CHECK(linked.error().contains("outside"));
  auto ignored = std::error_code{};
  fs::remove_all(root, ignored);
}

TEST_CASE("a parallel with isolated and plain items asks for the one child it starts", "[tool_changes]") {
  auto const built = changes::built_in();
  REQUIRE(built.has_value());
  auto const wants = [&](std::string_view lua) {
    auto out = std::string{};
    for (auto const& each : judged(*built, with_library(lua))) {
      INFO(each.finding_);
      if (each.finding_ == "cannot_tell") {
        out += "cannot_tell ";
      }
      for (auto const& child : each.replaced_by_) {
        if (child.starts_with("centurion-agent-call@") && each.finding_ == "must_change") {
          out += child.substr(child.find('@')) + " ";
        }
      }
    }
    return out;
  };
  auto const     items    = [](std::string_view list) { return std::format("wf.parallel({{ {} }})", list); };
  constexpr auto plain    = std::string_view{"function() return 'p' end"};
  constexpr auto isolated = std::string_view{"function() return 'q', { isolation = 'worktree' } end"};
  CHECK(wants(items(plain)) == "@5 ");
  CHECK(wants(items(isolated)) == "@6 ");
  CHECK(wants(items(std::format("{}, {}", plain, isolated))) == "@6 ");
  CHECK(wants(items(std::format("{}, {}", isolated, plain))) == "@6 ");
  // Which child starts is only known when the thunk runs.
  CHECK(wants(items("function() if x then return 'q', { isolation = 'worktree' } end return 'p' end")) == "@5 @6 ");
  // What cannot be seen cannot change that an isolated item starts `@6`.
  CHECK(wants(items(std::format("{}, make()", isolated))) == "@6 ");
  CHECK(wants(items(std::format("{}, make()", plain))).contains("cannot_tell"));
  CHECK(wants(items(std::format("{}, make()", plain))).find('@') == std::string::npos);
  // An item that may be replaced is not certain.
  CHECK(wants(std::format("local t = {{ {} }}\nt[1] = {}\nwf.parallel(t)", isolated, plain)) == "@5 @6 ");
}

TEST_CASE("a line ends at a carriage return as Lua ends it", "[tool_changes]") {
  auto const two = removed("centurion.agent@2");
  for (auto const* lua : {"-- ask\rwf.agent('p')", "-- ask\n\rwf.agent('p')", "-- ask\r\nwf.agent('p')",
                          "--[[ a\r]] wf.agent('p')", "--[ a\rwf.agent('p')", "x = 1 --\rwf.agent('p')",
                          "local s = 'a\\\r'; -- b\rwf.agent(s)", "local s = [[\r]] -- b\rwf.agent(s)"}) {
    INFO(lua);
    CHECK(says(judged(two, with_library(lua))) == "must_change");
  }
  auto const found = judged(two, with_library("-- a\r-- b\n\rwf.agent('p')"));
  REQUIRE(found.size() == 1);
  CHECK(found[0].where_ == "main.lua:4");
}

TEST_CASE("an answer comes within seconds whatever the file holds", "[tool_changes]") {
  auto const one    = removed("centurion.agent@1");
  auto const within = [&](std::string const& lua) {
    auto const files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = lua}};
    auto const from  = std::chrono::steady_clock::now();
    static_cast<void>(of_files(one, files, manifest_of()));
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - from).count();
  };
  auto const repeat = [](std::string_view line, int count) {
    auto out = std::string{};
    for (auto i = 0; i < count; ++i) {
      out += line;
    }
    return out;
  };
  auto const tools = "local wf = require('centurion.workflow')\nlocal q = { tools = {\n" + repeat("wf.tools.read_file,\n", 9000) +
                     "} }\n" + repeat("wf.tool_loop(q)\n", 9000);
  auto const keys  = with_library("local t = {\n" + repeat("a = 'x',\n", 20000) + "}\n" + repeat("wf.tool(t)\n", 12000));
  auto const same  = with_library("local d = { activity = 'a' }\n" + repeat("d.b = 1\n", 12000) + repeat("wf.tool(d)\n", 12000));
  auto const name  = "local n = 'x'\n" + repeat("workflow.activity('k', n)\n", 16000);
  auto const many  = "local a = {}\n" + repeat("a.x, ", 30000) + "a.y = 1\n";
  auto const lists = with_library("local function f()\n" + repeat("if x then return 'p' end\n", 8000) + "return 'p' end\n" +
                                  repeat("wf.parallel({ f })\n", 8000));
  auto const doubts = repeat("workflow.activity('k', n)\n", 16000);
  for (auto const* lua : {&tools, &keys, &same, &name, &many, &lists, &doubts}) {
    REQUIRE(lua->size() < (1U << 20U));
    INFO(lua->substr(0, 120));
    CHECK(within(*lua) < 10);
  }
}

TEST_CASE("ordinary shapes are followed, and no more than them", "[tool_changes]") {
  auto const two = removed("centurion.agent@2");
  for (auto const* lua : {"wf.agent(table.concat(lines, '\\n'))", "wf.agent(string.format('%s', x))", "wf.agent(tostring(x))",
                          "wf.agent(json.encode(x))", "wf.parallel({ function() return table.concat(l) end })"}) {
    INFO(lua);
    auto const built = changes::built_in();
    REQUIRE(built.has_value());
    CHECK_FALSE(says(judged(removed("centurion-agent-call@5", "bundle"), with_library(lua))).contains("cannot_tell"));
  }
  CHECK(says(judged(two, with_library("wf.agent(table.concat(lines))"))) == "must_change");
  for (auto const* lua :
       {"wf.agent(prompt_for(x))", "wf.agent(string.gsub(x, 'a', 'b'))", "string.format = f\nwf.agent(string.format(x))",
        "local string = s\nwf.agent(string.format(x))", "rawset(string, 'format', f)\nwf.agent(string.format(x))"}) {
    INFO(lua);
    CHECK(says(judged(two, with_library(lua))).contains("cannot_tell"));
  }

  auto const child = removed("b@1", "bundle");
  auto const scan  = std::string{"local items = {}\nfor i, name in ipairs(spec) do items[i] = { key = name } end\n"
                                 "workflow.children('g', { workflow = 'gallery', items = items })\n"};
  CHECK(says(judged(child, scan + "for _, item in ipairs(items) do workflow.child_result('g', item.key) end")) == "fine");
  CHECK(says(judged(child, scan + "for _, item in ipairs(items) do item.workflow = x end")) == "cannot_tell");
  CHECK(says(judged(child, scan + "for _, item in ipairs(items) do change(item) end")) == "cannot_tell");
  CHECK(says(judged(child, scan + "local each = ipairs(items)")) == "cannot_tell");

  // The translator writes this helper for every workflow that calls `agent()`.
  auto const helper = std::string{"local function js_agent(prompt, options)\n  js_cost_check()\n"
                                  "  local value, reply = wf.agent(prompt, options)\n"
                                  "  if reply ~= nil then js_cost_add(reply.cost_usd) end\n  return value, reply\nend\n"};
  auto const iso    = removed("centurion.agent@3");
  CHECK(says(judged(two, with_library(helper + "js_agent('p')"))) == "must_change");
  CHECK(says(judged(iso, with_library(helper + "js_agent('p', { label = 'l' })"))) == "fine");
  CHECK(says(judged(iso, with_library(helper + "js_agent('p', { isolation = 'worktree' })"))) == "must_change");
  CHECK(says(judged(iso, with_library(helper + "js_agent('p', input.o)"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library(helper + "local call = js_agent\ncall('p')"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library(helper + "js_agent(prompt_for(x))"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("local function f(p, o) o.isolation = x return wf.agent(p, o) end\nf('p', {})"))) ==
        "cannot_tell");
}

TEST_CASE("an odd form never ends in fine", "[tool_changes]") {
  auto const iso = removed("centurion.agent@3");
  CHECK(says(judged(iso, with_library("local o = {}\nlocal function f() return 'p', o end\nwf.parallel({ f })\n"
                                      "local p, got = f()\ngot.isolation = 'worktree'\nwf.parallel({ f })"))) != "fine");
  CHECK(says(judged(iso, with_library("rawset(table, 'insert', g)\nwf.agent('p')"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("local T = table\nwf.agent('p')"))) == "cannot_tell");
  CHECK(says(judged(iso, with_library("local _ENV = { wf = wf }\nwf.agent('p')"))).contains("cannot_tell"));
  auto const read_file = removed("centurion.check@1");
  CHECK(says(judged(read_file, with_library("local r = wf.tools.read_file\nr.activity = x"))) == "cannot_tell");
  CHECK(says(judged(read_file, with_library("change(wf.tools.read_file)"))) == "cannot_tell");
  CHECK(says(judged(read_file,
                    with_library("local r = wf.tools.read_file\nwf.tool_loop({ tools = { r, wf.tools.read_file } })"))) ==
        "fine");
  // A function written into a followed table is a write that cannot be read.
  CHECK(says(judged(iso, with_library("local t = {}\nif a then function t.check(v) end end\nwf.agent('p', t)"))) !=
        "must_change");
  CHECK(says(judged(iso, with_library("local t = {}\nif a then function t.isolation(v) end end\nwf.agent('p', t)"))) ==
        "cannot_tell");
}

TEST_CASE("tables nest as deep as Lua lets them", "[tool_changes]") {
  auto const one    = removed("centurion.agent@1");
  auto const nested = [](int depth) {
    return "return " + std::string(static_cast<std::size_t>(depth), '{') + std::string(static_cast<std::size_t>(depth), '}');
  };
  auto const read = [&](int depth) {
    auto const files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = nested(depth)}};
    return of_files(one, files, manifest_of());
  };
  CHECK(read(190) == "fine");
  CHECK(read(400) == "unread");
}

TEST_CASE("the strings' metatable changes what a call gives, so asking for it is never fine", "[tool_changes]") {
  auto const iso = removed("centurion.agent@3");
  for (auto const* lua : {"getmetatable('').__index.format = f\nwf.agent(string.format('x'))",
                          "local m = getmetatable(x)\nwf.agent('p')", "local g = getmetatable\nwf.agent('p')"}) {
    INFO(lua);
    CHECK(says(judged(iso, with_library(lua))).contains("cannot_tell"));
  }
  CHECK(says(judged(iso, with_library("local t = {}\ngetmetatable(t)\nwf.agent('p')"))) == "fine");
}

TEST_CASE("a child named without a version that the manifest does not list cannot be told", "[tool_changes]") {
  auto const five = removed("centurion-agent-call@5", "bundle");
  for (auto const* lua :
       {"workflow.child('k', 'centurion-agent-call', '{}')", "workflow.start('k', 'centurion-agent-call', '{}')",
        "local n = 'centurion-agent-call'\nworkflow.child('k', n, '{}')",
        "workflow.children('k', { workflow = 'centurion-agent-call', items = {} })",
        "workflow.children('k', { workflow = 'a@1', items = { { workflow = 'centurion-agent-call' } } })"}) {
    INFO(lua);
    auto const found = judged(five, lua);
    CHECK(says(found) == "cannot_tell");
    CHECK(found[0].replaced_by_ == std::vector<std::string>{"centurion-agent-call@5"});
  }
  CHECK(says(judged(five, "workflow.child('k', 'mine', '{}')", R"("children":["mine@2"])")) == "fine");
}

// A copy of the library that a bundle carries: this one with the child bundles of an earlier release.
auto older_library() -> std::pair<std::string, std::string> {
  auto in      = std::ifstream{fs::path{CENTURION_TOOL_CHANGES_DATA} / "../../../../lua/workflow.lua"};
  auto current = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  REQUIRE_FALSE(current.empty());
  auto older = current;
  for (auto const& [now, before] : {std::pair{"centurion-agent-call@5", "centurion-agent-call@2"},
                                    std::pair{"centurion-agent-call@6", "centurion-agent-call@3"}}) {
    auto const at = older.find(now);
    REQUIRE(at != std::string::npos);
    older.replace(at, std::string_view{now}.size(), before);
  }
  return {older, current};
}

auto of_copy(changes::change_list const& list, std::string const& copy, std::string const& current, std::string_view lua)
    -> std::vector<changes::finding> {
  auto const files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = std::string{lua}},
                                                    {.path_ = "centurion/workflow.lua", .text_ = copy}};
  auto const read  = changes::read_uses(manifest_of(""), files, list, current);
  REQUIRE(read.has_value());
  return changes::judge(*read, list, "9.0.0");
}

TEST_CASE("a bundle with its own copy of the library is judged by that copy", "[tool_changes]") {
  auto const [older, current] = older_library();
  auto const call             = with_library("wf.parallel({ function() return 'p' end })");

  auto const gone = of_copy(removed("centurion-agent-call@2", "bundle"), older, current, call);
  REQUIRE(says(gone) == "must_change");
  CHECK(gone[0].tool_ == "centurion-agent-call@2");
  CHECK(gone[0].stops_);
  CHECK(gone[0].where_ == "main.lua:2");
  // What this program's library starts is nothing to that copy.
  CHECK(says(of_copy(removed("centurion-agent-call@5", "bundle"), older, current, call)) == "fine");
  CHECK(says(of_copy(removed("wf.parallel", "library"), older, current, call)) == "fine");
  CHECK(says(of_copy(removed("centurion-agent-call@5", "bundle"), current, current, call)) == "must_change");
  // The options still decide which child it is.
  CHECK(says(of_copy(removed("centurion-agent-call@3", "bundle"), older, current, call)) == "fine");
}

TEST_CASE("a child that a copy of the library starts has to be listed", "[tool_changes]") {
  auto const [older, current] = older_library();
  auto const list             = changes::built_in();
  REQUIRE(list.has_value());
  auto const call = with_library("wf.parallel({ function() return 'p' end })");
  auto const copy = current + "\n-- this bundle's own\n";

  auto const unlisted = of_copy(*list, copy, current, call);
  REQUIRE(says(unlisted) == "must_change");
  CHECK(unlisted[0].tool_ == "wf.parallel");
  CHECK(unlisted[0].stops_);
  auto const files =
      std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = call}, {.path_ = "centurion/workflow.lua", .text_ = copy}};
  auto const read = changes::read_uses(manifest_of(R"("children":["centurion-agent-call@5"])"), files, *list, current);
  REQUIRE(read.has_value());
  CHECK(says(changes::judge(*read, *list, "9.0.0")) == "fine");
  // An older copy starts other children, so the rule of this program's says nothing of it.
  CHECK_FALSE(std::ranges::contains(of_copy(*list, older, current, call), std::string{"wf.parallel"}, &changes::finding::tool_));
}

TEST_CASE("a constant of a copy that cannot be followed is never fine", "[tool_changes]") {
  auto const [older, current] = older_library();
  auto const call             = with_library("return workflow.activity('a', wf.AGENT_ACTIVITY, '{}')");
  auto const found            = of_copy(removed("centurion.agent@1"), "wf = {}\nfunction wf.parallel(", current, call);
  REQUIRE(says(found) == "cannot_tell");
  CHECK(found[0].what_.contains("copy of the library"));
}

TEST_CASE("a copy of the library that cannot be followed is never fine", "[tool_changes]") {
  auto const [older, current] = older_library();
  auto const call             = with_library("wf.parallel({ function() return 'p' end })");
  auto const gone             = removed("centurion.agent@1");
  for (auto const* copy :
       {"wf = {}\nfunction wf.parallel(", "return 1",
        "local wf = {}\nfunction wf.parallel(t)\n  return workflow.child('k', 'x@1', '{}')\nend\nreturn wf",
        "local wf = {}\nfunction wf.parallel(t)\n  return workflow.activity('k', 'a@' .. t.n)\nend\nreturn wf"}) {
    INFO(copy);
    auto const found = of_copy(gone, copy, current, call);
    REQUIRE(says(found) == "cannot_tell");
    CHECK(found[0].what_.contains("copy of the library"));
  }
}
