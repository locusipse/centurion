// The list of tool changes against what this build serves, the last release, and the rehearsal of every shipped bundle.
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>

import std;
import centurion.daemon;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.lua;
import centurion.engine.runtime;
import centurion.engine.workflow;
import centurion.host.rehearsal;
import centurion.host.tool_changes;

namespace {

namespace changes   = centurion::host::tool_changes;
namespace rehearsal = centurion::host::rehearsal;
namespace engine    = centurion::engine;
namespace fs        = std::filesystem;

auto const plugin = fs::path{CENTURION_SOURCE} / "plugins/centurion/skills/author-workflow";

auto text_of(fs::path const& file) -> std::string {
  auto in = std::ifstream{file, std::ios::binary};
  REQUIRE(in.good());
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

struct scratch {
  fs::path path_ =
      fs::temp_directory_path() / std::format("centurion-tools-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  scratch() {
    fs::create_directories(path_);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    fs::remove_all(path_, ignored);
  }
};

auto composed() -> centurion::daemon::composition {
  auto made = centurion::daemon::compose(":memory:");
  REQUIRE(made.has_value());
  return std::move(*made);
}

// Every tool this build serves, with the digest of its contract and code.
auto served(std::string_view added = "") -> changes::served_tools {
  auto       out  = changes::served_tools{};
  auto       all  = composed();
  auto const sha  = [](std::string_view text) { return engine::crypto::sha256_hex(text); };
  auto       code = std::map<std::string, std::string>{};
  all.extensions_->bind_lua_activities(
      [&code](std::string const& name, engine::extension::lua_activity_source const& source) {
        code[name] = source.surface_ + "\n" + source.source_;
        return engine::extension::activity_factory{};
      },
      *all.executor_);
  for (auto const& each : all.extensions_->authorized_contracts()) {
    out[{"activity", each.qualified_name_}] =
        sha(std::format("{}\n{}\n{}\n{}\n{}", each.input_schema_digest_, each.result_schema_digest_, each.result_nullable_,
                        each.required_capabilities_json_, code[each.qualified_name_]));
  }
  for (auto const& each : all.options_.capabilities_) {
    auto const& descriptor = each->descriptor();
    out[{"capability", descriptor.name_}] =
        sha(std::format("{}\n{}\n{}\n{}", descriptor.version_, descriptor.input_schema_digest_, descriptor.output_schema_digest_,
                        descriptor.limits_schema_digest_));
  }
  for (auto const& module : all.options_.lua_modules_) {
    if (module.name_ == "centurion.workflow") {
      out[{"library", module.name_}] = sha(module.source_);
      for (auto const& function : changes::library_functions(module.source_)) {
        out[{"library", function}] = "";
      }
    }
  }
  auto host = engine::runtime::runtime::open(all.options_);
  REQUIRE(host.has_value());
  for (auto number = 0; number < 40; ++number) {
    auto const surface = number == 0 ? std::string{"lua-5.5"} : std::format("lua-5.5-v{}", number);
    if (host->evaluators().find(surface)) {
      out[{"surface", surface}] = "";
    }
    auto const activity = std::format("lua-5.5-activity-v{}", number);
    if (engine::lua::serves_activity_surface(activity)) {
      out[{"surface", activity}] = "";
    }
  }
  auto const folders = changes::bundle_folders(plugin / "library");
  REQUIRE(folders.has_value());
  for (auto const& folder : *folders) {
    auto const read = changes::read_bundle(folder);
    REQUIRE(read.has_value());
    // The child's manifest is part of it: its contract and what it needs.
    auto text = read->manifest_ + std::string{added};
    for (auto const& file : read->files_) {
      text += file.path_ + "\n" + file.text_;
    }
    out[{"bundle", std::format("{}@{}", read->name_, read->version_)}] = sha(text);
  }
  auto const manifest = text_of(plugin / "library/agent-call/bundle.json");
  auto const written  = std::string_view{R"("schema_version": 2)"};
  REQUIRE(manifest.contains(written));
  for (auto form = 1; form < 5; ++form) {
    auto other = manifest;
    other.replace(other.find(written), written.size(), std::format(R"("schema_version": {})", form));
    if (engine::runtime::parse_bundle_manifest(other)) {
      out[{"manifest", std::format("manifest@{}", form)}] = "";
    }
  }
  return out;
}

auto released() -> std::string {
  return text_of(fs::path{CENTURION_SOURCE} / "src/tools/released.json");
}

auto list() -> changes::change_list {
  auto built = changes::built_in();
  REQUIRE(built.has_value());
  return std::move(*built);
}

auto lines(std::vector<std::string> const& problems) -> std::string {
  auto out = std::string{};
  for (auto const& each : problems) {
    out += each + "\n";
  }
  return out;
}

} // namespace

TEST_CASE("the list of changes accounts for every difference from the last release", "[tool_changes]") {
  auto const now = served();
  // How released.json is written again after a release: see the guide of the list.
  if (auto const* file = std::getenv("CENTURION_WRITE_RELEASED")) {
    std::ofstream{file} << changes::write_released(CENTURION_VERSION, now, list());
  }
  CHECK(lines(changes::unaccounted(now, released(), list(), CENTURION_VERSION)) == "");
}

TEST_CASE("a tool that goes, or changes, without an entry is reported", "[tool_changes]") {
  auto const now     = served();
  auto const changed = [&](std::string const& kind, std::string const& name) {
    auto other = now;
    REQUIRE(other.contains({kind, name}));
    other[{kind, name}] = "another";
    return lines(changes::unaccounted(other, released(), list(), CENTURION_VERSION));
  };
  auto fewer = now;
  REQUIRE(fewer.erase({"activity", "centurion.agent@1"}) == 1);
  CHECK(lines(changes::unaccounted(fewer, released(), list(), CENTURION_VERSION))
            .contains("activity centurion.agent@1 is gone and has no entry"));
  CHECK(changed("activity", "centurion.check@1").contains("activity centurion.check@1 changed"));
  CHECK(changed("capability", "process.exec").contains("capability process.exec changed"));
  // The library changed once since the release and has its entry; one more byte is not that entry's.
  CHECK(changed("library", "centurion.workflow").contains("library centurion.workflow changed"));
  auto more                   = now;
  more[{"library", "wf.new"}] = "";
  CHECK(lines(changes::unaccounted(more, released(), list(), CENTURION_VERSION)).contains("library wf.new is new"));
  auto extra = list();
  extra.entries_.push_back(
      {.tool_ = "centurion.check@1", .kind_ = "activity", .change_ = "removed", .in_ = CENTURION_VERSION, .what_ = "w"});
  CHECK(lines(changes::unaccounted(now, released(), extra, CENTURION_VERSION)).contains("shows in no difference"));
}

TEST_CASE("the table of the library names the tools its functions' code reads", "[tool_changes]") {
  auto const source  = text_of(fs::path{CENTURION_SOURCE} / "lua/workflow.lua");
  auto const reaches = changes::library_reaches(source);
  auto const table   = list().library_;
  for (auto const& [function, tools] : reaches) {
    auto listed = std::set<std::string>{};
    if (auto const found = table.find(function); found != table.end()) {
      for (auto const& rule : found->second) {
        listed.insert(rule.tool_);
      }
    }
    // A function that starts the library's child also reaches what that child calls, which its own text does not name.
    if (function == "parallel") {
      CHECK(listed.erase("centurion.agent@2") == 1);
      CHECK(listed.erase("centurion.agent@3") == 1);
    }
    INFO("wf." << function);
    CHECK(listed == tools);
  }
}

TEST_CASE("the check foresees every tool a rehearsal of a shipped bundle reaches", "[tool_changes]") {
  auto       all = composed();
  auto const host =
      rehearsal::served{.activities_ = all.extensions_->authorized_contracts(), .modules_ = all.options_.lua_modules_};
  auto const with        = std::vector<fs::path>{plugin / "library", plugin / "examples"};
  auto const known       = list();
  auto       count       = 0;
  auto       all_reached = std::set<std::string>{};
  for (auto const& parent : with) {
    auto const folders = changes::bundle_folders(parent);
    REQUIRE(folders.has_value());
    for (auto const& folder : *folders) {
      INFO(folder.string());
      auto const bundle = changes::read_bundle(folder);
      REQUIRE(bundle.has_value());
      auto const read = changes::read_uses(bundle->manifest_, bundle->files_, known);
      REQUIRE(read.has_value());
      CHECK(read->doubts_.empty());
      auto const space = scratch{};
      auto const done  = rehearsal::rehearse(folder, text_of(folder / rehearsal::script_file), with, host, space.path_);
      REQUIRE(done.has_value());
      auto foreseen = std::set<std::string>{};
      for (auto const& use : read->uses_) {
        foreseen.insert(use.tool_);
      }
      for (auto const& each : done->cases_) {
        for (auto const& tool : each.activities_) {
          INFO("reached " << tool);
          CHECK(foreseen.contains(tool));
          all_reached.insert(tool);
        }
        for (auto const& child : each.children_) {
          INFO("reached " << child);
          CHECK(foreseen.contains(child));
        }
      }
      ++count;
    }
  }
  CHECK(count >= 13);
  // Not an empty comparison: the rehearsals do reach tools, among them ones only the library names.
  for (auto const* tool :
       {"centurion.agent@1", "centurion.agent@2", "centurion.check@1", "centurion.turn@1", "centurion.read_file@1"}) {
    INFO(tool);
    CHECK(all_reached.contains(tool));
  }
}

TEST_CASE("a removed tool is found in every shipped bundle that uses it and in no other", "[tool_changes]") {
  auto const known = list();
  auto const only  = changes::parse_list(
      R"({"schema_version":1,"entries":[{"tool":"centurion.agent@1","kind":"activity","change":"removed","in":"9.0.0","must_change":true,"what":"gone"}]})",
      &known);
  REQUIRE(only.has_value());
  auto named = std::set<std::string>{};
  for (auto const* parent : {"library", "examples"}) {
    auto const folders = changes::bundle_folders(plugin / parent);
    REQUIRE(folders.has_value());
    for (auto const& folder : *folders) {
      auto const bundle = changes::read_bundle(folder);
      REQUIRE(bundle.has_value());
      auto const read = changes::read_uses(bundle->manifest_, bundle->files_, *only);
      REQUIRE(read.has_value());
      if (!changes::judge(*read, *only, CENTURION_VERSION).empty()) {
        named.insert(folder.filename().string());
      }
    }
  }
  CHECK(named == std::set<std::string>{"agent-answer", "agent-call-v1"});
}

TEST_CASE("after 0.5.0 a tool goes only when a release before announced it", "[tool_changes]") {
  auto const entry = [](std::string_view change, std::string_view in, std::string_view announced_in) {
    return changes::entry{.tool_         = "a@1",
                          .kind_         = "activity",
                          .change_       = std::string{change},
                          .in_           = std::string{in},
                          .announced_in_ = std::string{announced_in},
                          .what_         = "goes",
                          .must_change_  = true};
  };
  // What release 0.6.0 wrote down: with the announcement in its list, or without.
  auto const released = [&](bool said) {
    auto list = changes::change_list{};
    if (said) {
      list.entries_.push_back(entry("announced", "0.7.0", ""));
    }
    return changes::write_released("0.6.0", {{{"activity", "a@1"}, "x"}}, list);
  };
  auto const gone = [&](bool said, std::string_view announced_in) {
    auto list = changes::change_list{};
    list.entries_.push_back(entry("removed", "0.7.0", announced_in));
    return lines(changes::unaccounted({}, released(said), list, "0.7.0"));
  };
  CHECK(gone(true, "0.6.0") == "");
  CHECK(gone(true, "").contains("announced"));
  CHECK(gone(true, "0.7.0").contains("announced"));
  // Naming a release that did not say it is no notice.
  CHECK(gone(false, "0.6.0").contains("announced"));
}

TEST_CASE("after a release, a changed manifest of a library child needs its entry", "[tool_changes]") {
  auto const now      = served();
  auto const released = changes::write_released(CENTURION_VERSION, now, list());
  auto const listed   = list();
  auto       quiet    = changes::change_list{};
  CHECK(lines(changes::unaccounted(now, released, quiet, CENTURION_VERSION)) == "");
  CHECK(lines(changes::unaccounted(served(" "), released, quiet, CENTURION_VERSION))
            .contains("bundle centurion-agent-call@6 changed"));
}

TEST_CASE("the check reads every surface this build serves, and no other", "[tool_changes]") {
  auto const known = list();
  auto const reads = [&](std::string const& surface) {
    auto const manifest =
        std::format(R"({{"schema_version":2,"name":"x","version":1,"engine_version":"{}","entry":"main.lua"}})", surface);
    auto const files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = "return 1"}};
    return changes::read_uses(manifest, files, known).has_value();
  };
  auto const now = served();
  // A number may be skipped, so each one is asked for by itself, past the newest too.
  for (auto number = 1; number < 40; ++number) {
    auto const surface = std::format("lua-5.5-v{}", number);
    INFO(surface);
    CHECK(reads(surface) == now.contains({"surface", surface}));
  }
  CHECK(reads("lua-5.5"));
}

TEST_CASE("the reader reads every Lua file of the repository", "[tool_changes]") {
  auto const known = list();
  auto       count = 0;
  for (auto const* folder : {"lua", "plugins", "src"}) {
    for (auto const& each : fs::recursive_directory_iterator{fs::path{CENTURION_SOURCE} / folder}) {
      if (!each.is_regular_file() || each.path().extension() != ".lua") {
        continue;
      }
      auto const files = std::vector<changes::lua_file>{{.path_ = "main.lua", .text_ = text_of(each.path())}};
      auto const read  = changes::read_uses(
          R"({"schema_version":2,"name":"x","version":1,"engine_version":"lua-5.5-v12","entry":"main.lua"})", files, known);
      INFO(each.path().string());
      // A file that requires a module of its own folder is not whole here; nothing else may stop the reading.
      if (!read) {
        CHECK(read.error().contains("which is not in the folder"));
      }
      ++count;
    }
  }
  CHECK(count > 20);
}
