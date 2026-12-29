// Workflow folders: the setting, the prefixed names, listing and starting by name.
#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

import std;
import centurion.cmd.centurion.application;
import centurion.config;
import centurion.daemon;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host;
import centurion.host.workflow_folders;

namespace {

namespace app     = centurion::cmd::centurion;
namespace engine  = centurion::engine;
namespace folders = centurion::host::workflow_folders;
namespace fs      = std::filesystem;

constexpr std::string_view echo_schema = R"({"type":"object","required":["text"],"properties":{"text":{"type":"string"}}})";

// `test.echo@1`: returns its input.
class echo_handler final : public engine::extension::activity_handler {
public:
  auto execute(engine::async::task_scope& /*owned_work*/, engine::activity::activity_context context)
      -> engine::async::task<engine::activity::execution_result> override {
    co_return engine::activity::execution_result{.status_        = engine::activity::execution_status::succeeded,
                                                 .result_json_   = std::move(context.claim_.activity_.input_json_),
                                                 .error_class_   = {},
                                                 .error_message_ = {},
                                                 .error_json_    = std::nullopt,
                                                 .retry_after_   = std::nullopt};
  }
};

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

// A home of its own, with folders beside it, and `centurion` over a database in it.
struct bench {
  fs::path root_ = fs::temp_directory_path() /
                   std::format("centurion-folders-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  fs::path home_ = root_ / "home";
  std::optional<std::string>                   before_;
  engine::async::thread_executor               executor_;
  std::shared_ptr<engine::extension::registry> registry_;
  engine::runtime::runtime_options             base_;

  bench() {
    fs::create_directories(home_);
    if (auto const* value = std::getenv("CENTURION_HOME")) {
      before_ = value;
    }
    ::setenv("CENTURION_HOME", home_.c_str(), 1);
    auto made = centurion::host::make_extensions(executor_);
    REQUIRE(made.has_value());
    registry_ = std::move(*made);
    auto const descriptor =
        engine::extension::activity_descriptor{.namespace_               = "test",
                                               .name_                    = "echo",
                                               .contract_version_        = 1,
                                               .input_schema_digest_     = engine::crypto::sha256_hex(echo_schema),
                                               .result_schema_digest_    = engine::crypto::sha256_hex(echo_schema),
                                               .result_nullable_         = false,
                                               .effect_                  = engine::store::activity_effect::pure,
                                               .required_capabilities_   = {},
                                               .max_concurrent_attempts_ = 1};
    REQUIRE(registry_->register_extension(descriptor, [] { return std::make_unique<echo_handler>(); }, executor_).has_value());
    REQUIRE(registry_->authorize(descriptor.qualified_name(), {}).has_value());
    base_ = centurion::host::runtime_options(root_ / "centurion.db", registry_);
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    before_ ? ::setenv("CENTURION_HOME", before_->c_str(), 1) : ::unsetenv("CENTURION_HOME");
    auto ignored = std::error_code{};
    fs::remove_all(root_, ignored);
  }

  static void write(fs::path const& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    std::ofstream{file, std::ios::binary | std::ios::trunc} << text;
  }

  void settings(std::string_view text) const {
    write(home_ / "config.toml", text);
  }

  static auto entry(std::string_view label, fs::path const& folder) -> std::string {
    return std::format("[workflow_folder.\"{}\"]\npath = \"{}\"\n", label, folder.string());
  }

  // A folder that declares @p prefix.
  auto folder(std::string_view directory, std::string_view prefix) const -> fs::path {
    auto const path = root_ / directory;
    write(path / "workflows.json", std::format(R"({{"schema_version":1,"prefix":"{}"}})", prefix));
    return path;
  }

  // A workflow that completes with `{"said": <what>}` through `test.echo@1`.
  static void workflow(fs::path const& folder, std::string_view name, std::string_view said = "hi") {
    write(
        folder / name / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"needs":[],"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5",
"engine_version":"lua-5.5-v5","input_contract":{{"schema_version":1,"additional_properties":false,"required":{{}}}},
"authorized_principals":["local"]}})",
            name));
    write(folder / name / "main.lua",
          std::format(R"lua(local reply = json.decode(workflow.activity("echo", "test.echo@1", json.encode({{ text = "{}" }})))
workflow.complete(json.encode({{ said = reply.text }})))lua",
                      said));
  }

  auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", base_.database_.path_});
    auto application = app::make_application(base_, engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  auto start(std::string const& name) const -> outcome {
    return cli({"--json", "run", "start", name, "--wait", "--timeout", "30"});
  }
};

auto settings_of(std::string_view text) -> std::expected<std::vector<folders::entry>, std::string> {
  auto const parsed = centurion::config::parse(text, "config.toml");
  REQUIRE(parsed.has_value());
  return folders::entries(*parsed, "/home/x/.centurion");
}

} // namespace

TEST_CASE("the workflow folder setting is a table for each folder, absolute or inside the home", "[centurion][workflows]") {
  auto const none = settings_of("[daemon]\nidle_exit = \"5m\"\n");
  REQUIRE(none.has_value());
  CHECK(none->empty());

  auto const two = settings_of("[workflow_folder.\"b\"]\npath = \"share/flows/\"\n[workflow_folder.\"a\"]\npath = \"/opt/a\"\n");
  REQUIRE(two.has_value());
  REQUIRE(two->size() == 2);
  CHECK((*two)[0].path_ == "/opt/a");
  CHECK((*two)[1].path_ == "/home/x/.centurion/share/flows");
}

TEST_CASE("a bad workflow folder setting is refused by its key", "[centurion][workflows]") {
  for (auto const text : std::array<std::string_view, 11>{
           "workflow_folder = \"/opt/a\"\n", "[workflow_folder]\npath = \"/opt/a\"\n", "[workflow_folder.\"a\"]\n",
           "[workflow_folder.\"a\"]\npath = 3\n", "[workflow_folder.\"a\"]\npath = \"\"\n",
           "[workflow_folder.\"a\"]\npath = \"../flows\"\n", "[workflow_folder.\"a\"]\npath = \"x/../..\"\n",
           "[workflow_folder.\"a\"]\npath = \"~/flows\"\n", "[workflow_folder]\n", "[workflow_folder]\nfolder = \"/x\"\n",
           "[workflow_folder]\npaths = \"/x\"\n"}) {
    CAPTURE(text);
    auto const read = settings_of(text);
    REQUIRE_FALSE(read.has_value());
    CHECK(read.error().contains("workflow_folder"));
  }
}

TEST_CASE("prefixes and names have one form, which no path fits", "[centurion][workflows]") {
  CHECK(folders::valid_prefix("acme-2"));
  CHECK(folders::valid_name("read-and.answer_2"));
  for (auto const bad : std::array<std::string_view, 8>{"", ".", "..", "a/b", "A", "a@1", "-a", "a b"}) {
    CAPTURE(bad);
    CHECK_FALSE(folders::valid_prefix(bad));
    CHECK_FALSE(folders::valid_name(bad));
  }
  CHECK_FALSE(folders::valid_prefix(std::string(33, 'a')));
  CHECK_FALSE(folders::valid_name(std::string(65, 'a')));
}

TEST_CASE("a prefixed name starts the folder's workflow, and a run keeps what it started with", "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  bench::workflow(acme, "extract", "first");
  bench::workflow(acme, "child", "child");
  space.settings(bench::entry("acme", acme));

  auto const started = space.start("acme/extract");
  INFO(started.out_ << started.err_);
  REQUIRE(started.code_ == 0);
  CHECK(started.out_.contains("first"));
  auto const run = engine::json::document::parse(started.out_);
  REQUIRE(run.has_value());
  auto const id = run->root().at_pointer("/id").and_then([](engine::json::value v) { return v.get<std::string>(); });
  REQUIRE(id.has_value());

  // The others of its folder are installed with it, so it can call them by name.
  auto const listed = space.cli({"bundle", "list"});
  CHECK(listed.out_.contains("acme/extract@1"));
  CHECK(listed.out_.contains("acme/child@1"));

  // A changed file under the installed version is refused, as for `bundle install`; the run replays what it ran.
  bench::workflow(acme, "extract", "second");
  auto const changed = space.start("acme/extract");
  CHECK(changed.code_ != 0);
  CHECK(changed.err_.contains("acme/extract"));
  fs::remove_all(acme);
  auto const replayed = space.cli({"--json", "run", "replay", *id});
  INFO(replayed.out_ << replayed.err_);
  CHECK(replayed.out_.contains("consistent"));
}

TEST_CASE("an unset workflow folder setting leaves names to the installed bundles", "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  bench::workflow(acme, "extract");

  auto const started = space.start("acme/extract");
  CHECK(started.code_ != 0);
  CHECK_FALSE(started.err_.contains("workflow_folder"));

  auto const listed = space.cli({"--json", "workflow", "list"});
  CHECK(listed.code_ == 0);
  CHECK(listed.out_.contains(R"("folders":[],"workflows":[])"));
}

TEST_CASE("workflow list reports each problem and hides no other workflow", "[centurion][workflows]") {
  auto const space = bench{};
  auto const one   = space.folder("one", "acme");
  auto const two   = space.folder("two", "acme");
  auto const none  = space.root_ / "undeclared";
  bench::workflow(one, "good");
  bench::workflow(one, "twice");
  bench::workflow(two, "twice");
  bench::write(one / "broken" / "bundle.json", "{");
  bench::write(
      one / "climbs" / "bundle.json",
      R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"needs":[],"name":"../x","version":1,"entry":"main.lua",
"lua_version":"5.5","engine_version":"lua-5.5-v5","input_contract":{"schema_version":1,"additional_properties":false,"required":{}}})");
  bench::workflow(none, "lost");
  fs::create_directory_symlink(one, space.root_ / "also-one");
  // A workflow directory that links out of its folder is not one of its workflows.
  auto const outside = space.folder("outside", "other");
  bench::workflow(outside, "escaped");
  fs::create_directory_symlink(outside / "escaped", two / "escaped");
  space.settings(bench::entry("a", one) + bench::entry("b", two) + bench::entry("c", space.root_ / "also-one") +
                 bench::entry("d", space.root_ / "missing") + bench::entry("e", none));

  auto const listed = space.cli({"workflow", "list"});
  INFO(listed.out_ << listed.err_);
  CHECK(listed.code_ == 0);
  CHECK(listed.out_.contains("acme/good@1"));
  CHECK(listed.out_.contains(std::format("two workflows are named acme/twice: {} and {}; neither runs",
                                         (one / "twice" / "bundle.json").string(), (two / "twice" / "bundle.json").string())));
  CHECK(listed.out_.contains("is the folder of the entry \"a\"; it is read once"));
  CHECK(listed.out_.contains("is not a folder that can be read"));
  CHECK(listed.out_.contains("a folder declares its prefix there"));
  CHECK(listed.out_.contains("the name '../x'"));
  CHECK(listed.out_.contains("resolves outside its folder"));
  CHECK_FALSE(listed.out_.contains("acme/lost"));

  auto const json = space.cli({"--json", "workflow", "list"});
  auto const read = engine::json::document::parse(json.out_);
  REQUIRE(read.has_value());
  CHECK(json.out_.contains(R"("format":"centurion.workflows.v1")"));

  // Neither of the two runs, by any command that takes the name; the others do.
  for (auto const& words : std::vector<std::vector<std::string>>{
           {"run", "start", "acme/twice"}, {"delivery", "start", "acme/twice"}, {"workflow", "install", "acme/twice"}}) {
    auto const refused = space.cli(words);
    CAPTURE(words);
    CHECK(refused.code_ != 0);
    CHECK(refused.err_.contains("neither runs"));
  }
  auto const good = space.start("acme/good");
  INFO(good.out_ << good.err_);
  CHECK(good.code_ == 0);
  CHECK_FALSE(space.cli({"bundle", "list"}).out_.contains("acme/twice"));
}

TEST_CASE("workflow install installs by name, and a bad setting stops only what reads it", "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  bench::workflow(acme, "extract");
  space.settings(bench::entry("acme", acme));

  auto const installed = space.cli({"workflow", "install"});
  INFO(installed.out_ << installed.err_);
  CHECK(installed.code_ == 0);
  CHECK(installed.out_.contains("installed acme/extract@1"));
  CHECK(space.cli({"workflow", "install", "acme/extract@1"}).out_.contains("unchanged acme/extract@1"));
  CHECK(space.cli({"workflow", "install", "acme/nothing"}).code_ != 0);

  space.settings("[workflow_folder.\"acme\"]\npath = 1\n");
  for (auto const& words : std::vector<std::vector<std::string>>{{"workflow", "list"}, {"run", "start", "acme/extract"}}) {
    auto const refused = space.cli(words);
    CAPTURE(words);
    CHECK(refused.code_ != 0);
    CHECK(refused.err_.contains(R"(workflow_folder."acme".path)"));
  }
  // A name without a prefix reads no folder.
  CHECK_FALSE(space.cli({"run", "start", "extract"}).err_.contains("workflow_folder"));
}

TEST_CASE("a workflow that cannot be reached is listed with its problem, and install names every one it refuses",
          "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  bench::workflow(acme, "good");
  fs::create_directories(acme / "dangling");
  fs::create_symlink("/nonexistent", acme / "dangling" / "bundle.json");
  bench::workflow(acme, "noread");
  fs::permissions(acme / "noread", fs::perms::none);
  bench::write(acme / "broken" / "bundle.json", "{");
  space.settings(bench::entry("acme", acme));

  auto const listed    = space.cli({"--json", "workflow", "list"});
  auto const installed = space.cli({"workflow", "install"});
  fs::permissions(acme / "noread", fs::perms::owner_all);

  INFO(listed.out_ << listed.err_);
  CHECK(listed.out_.contains((acme / "dangling").string()));
  CHECK(listed.out_.contains((acme / "noread").string()));
  CHECK_FALSE(listed.out_.contains("resolves outside its folder"));

  INFO(installed.out_ << installed.err_);
  CHECK(installed.code_ != 0);
  CHECK(installed.out_.contains("installed acme/good@1"));
  for (auto const* each : {"broken", "dangling", "noread"}) {
    INFO(each);
    CHECK(installed.err_.contains((acme / each).string()));
  }
}

namespace {

// A manifest of the current form for a workflow named @p name; @p purpose and @p pools are written as given.
auto full_manifest(std::string_view name, std::string_view purpose = "Says hi.", std::string_view pools = "{}") -> std::string {
  return std::format(R"({{"schema_version":2,"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5",
"engine_version":"lua-5.5-v5","input_contract":{{"schema_version":1,"additional_properties":false,"required":{{}}}},
"authorized_principals":["local"],"purpose":"{}","requires":[],"output_contract":{{"required":{{}}}},"needs":[],"pools":{},
"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[]}})",
                     name, purpose, pools);
}

} // namespace

TEST_CASE("a workflow installed from a folder keeps its manifest and its pools", "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  bench::write(acme / "heavy" / "bundle.json", full_manifest("heavy", "Says hi.", R"({"heavy":1})"));
  bench::write(acme / "heavy" / "main.lua", "workflow.complete(json.encode({}))");
  space.settings(bench::entry("acme", acme));
  auto const installed = space.cli({"workflow", "install", "acme/heavy"});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);

  auto host = engine::runtime::runtime::open(space.base_);
  REQUIRE(host.has_value());
  auto const found = host->bundles().find("acme/heavy", 1);
  REQUIRE((found && *found));
  CHECK((**found).identity_.manifest_json_.contains(R"("purpose":"Says hi.")"));
  REQUIRE((**found).identity_.pools_.size() == 1);
  CHECK((**found).identity_.pools_.front().pool_ == "heavy");
}

TEST_CASE("a bundle in the earlier form is refused with the command that converts it", "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  bench::write(acme / "old" / "bundle.json", R"({"schema_version":1,"name":"old","version":1,"entry":"main.lua",
"lua_version":"5.5","engine_version":"lua-5.5-v5","input_contract":{"schema_version":1,"additional_properties":false,
"required":{}},"authorized_principals":["local"]})");
  bench::write(acme / "old" / "main.lua", "workflow.complete(json.encode({}))");
  space.settings(bench::entry("acme", acme));
  for (auto const& words :
       {std::vector<std::string>{"workflow", "list"}, std::vector<std::string>{"workflow", "install", "acme/old"},
        std::vector<std::string>{"bundle", "install", (acme / "old").string()}}) {
    auto const ran = space.cli(words);
    INFO(ran.out_ << ran.err_);
    auto const said = ran.out_ + ran.err_;
    CHECK(said.contains("Missing: purpose"));
    CHECK(said.contains("centurion workflow convert "));
    CHECK(said.contains("acme/old"));
  }
}

TEST_CASE("a field left as TODO is refused by every install", "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  bench::write(acme / "draft" / "bundle.json", full_manifest("draft", "TODO"));
  bench::write(acme / "draft" / "main.lua", "workflow.complete(json.encode({}))");
  space.settings(bench::entry("acme", acme));
  for (auto const& words : {std::vector<std::string>{"workflow", "install", "acme/draft"},
                            std::vector<std::string>{"bundle", "install", (acme / "draft").string()},
                            std::vector<std::string>{"bundle", "install", acme.string()},
                            std::vector<std::string>{"run", "start", "acme/draft", "--wait", "--timeout", "30"}}) {
    auto const ran = space.cli(words);
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("purpose still says TODO"));
  }
}

TEST_CASE("a finished run that logged nothing still has a list of log lines", "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  bench::write(acme / "quiet" / "bundle.json", R"({"schema_version":2,"name":"quiet","version":1,"entry":"main.lua",
"lua_version":"5.5","engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":false,
"required":{}},"authorized_principals":["local"],"purpose":"Says nothing.","requires":[],
"output_contract":{"required":{"result":"object","logs":"array"}},"needs":[],"pools":{},"options":{},"steps":[],"gates":[],
"children":[],"effects":{"writes":[],"never":[]},"slots":[]})");
  bench::write(acme / "quiet" / "main.lua", R"lua(local wf = require("centurion.workflow")
assert(json.encode(wf.refusals()) == "[]")
wf.finish({ ok = true }))lua");
  space.settings(bench::entry("acme", acme));
  auto const ran = space.start("acme/quiet");
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  CHECK(ran.out_.contains(R"("logs":[])"));
}

namespace {

// A bundle of the earlier form that stops at a gate, calls an agent and starts two child runs, with the child bundle in a
// folder of its own.
struct earlier_flow {
  fs::path flow_;
  fs::path library_;

  explicit earlier_flow(fs::path const& root) : flow_(root / "flows" / "flow"), library_(root / "library") {
    bench::write(flow_ / "bundle.json", R"({"schema_version":1,"name":"flow","version":1,"entry":"main.lua",
"lua_version":"5.5","engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":false,
"required":{"task":"string"}},"authorized_principals":["local"],"grants":[
{"capability":"agent.run","limits":{"repository":"/nowhere","vendors":["claude"],"models":["haiku"],"efforts":["low"],
"tools":["Read"],"max_budget_usd":1,"max_deadline_ms":600000}},
{"capability":"store.put","limits":{"records":["gate","gate_settlement"]}},
{"capability":"store.read","limits":{"records":["gate_answer","steering_note"]}}]})");
    bench::write(flow_ / "main.lua", R"lua(local wf = require("centurion.workflow")
wf.defaults({ model = "haiku", effort = "low" })
if not wf.gate("start", "Start?") then
  wf.fail("rejected", "not started")
end
wf.agent("Say hi")
wf.parallel({ function() return "a" end, function() return "b" end })
wf.finish({ ok = true }))lua");
    bench::write(library_ / "agent-call" / "bundle.json", R"({"schema_version":1,"name":"centurion-agent-call","version":5,
"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,
"additional_properties":true,"required":{}},"authorized_principals":["local"]})");
    bench::write(library_ / "agent-call" / "main.lua", R"lua(local wf = require("centurion.workflow")
return wf.run_child(2))lua");
  }

  // The converted manifest with its placeholders filled in, as a person would.
  void fill() const {
    auto text = read(flow_ / "bundle.json");
    for (auto const& [from, to] : std::vector<std::pair<std::string, std::string>>{
             {R"("purpose": "TODO")", R"("purpose": "Greets after a gate.")"},
             {R"("requires": "TODO")", R"("requires": [])"},
             {R"("output_contract": "TODO")", R"("output_contract": {"required": {"logs": "array"}})"},
             {R"("effects": "TODO")", R"("effects": {"writes": [], "never": []})"}}) {
      auto const at = text.find(from);
      REQUIRE(at != std::string::npos);
      text.replace(at, from.size(), to);
    }
    bench::write(flow_ / "bundle.json", text);
  }

  static auto read(fs::path const& file) -> std::string {
    auto in = std::ifstream{file, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  }
};

} // namespace

TEST_CASE("workflow convert fills the lists from a rehearsal, and rehearse holds the bundle to them",
          "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  auto const flow  = earlier_flow{space.root_};
  auto const words = [&](std::string_view verb) {
    return std::vector<std::string>{"workflow", std::string{verb}, flow.flow_.string(), "--with", flow.library_.string()};
  };

  auto const converted = space.cli(words("convert"));
  INFO(converted.out_ << converted.err_);
  REQUIRE(converted.code_ == 0);
  CHECK(converted.out_.contains("fill in"));
  CHECK(converted.out_.contains("there is no rehearsal.json"));
  CHECK_FALSE(converted.err_.contains("warning"));
  auto const text = earlier_flow::read(flow.flow_ / "bundle.json");
  INFO(text);
  CHECK(text.contains(R"("schema_version": 2)"));
  CHECK(text.contains(R"("version": 2)"));
  CHECK(text.contains(R"("needs": [)"));
  CHECK_FALSE(text.contains("grants"));
  CHECK(text.contains(R"("id": "start")"));
  CHECK(text.contains(R"("id": "phase-*.agent")"));
  CHECK(text.contains(R"("kind": "model")"));
  CHECK(text.contains(R"("kind": "child")"));
  CHECK(text.contains(R"("bundle": "centurion-agent-call@5")"));
  CHECK(text.contains(R"("children": ["centurion-agent-call@5"])"));
  CHECK(text.contains(R"("kind": "approval")"));

  CHECK(space.cli(words("convert")).code_ != 0); // only the earlier form is rewritten
  CHECK(space.cli({"bundle", "install", flow.flow_.string()}).code_ != 0);
  flow.fill();
  // The child is still of the earlier form, which the rehearsal takes as it finds it.
  bench::write(flow.flow_ / "rehearsal.json", R"({"schema_version":1,"cases":[
{"name":"approved","input":{"task":"x"}},
{"name":"rejected","input":{"task":"x"},"ends":"failed","gates":{"start":"reject"}}]})");
  auto const agreed = space.cli(words("rehearse"));
  INFO(agreed.out_ << agreed.err_);
  CHECK(agreed.code_ == 0);
  CHECK(agreed.out_.contains("case approved: completed"));
  CHECK(agreed.out_.contains("case rejected: failed"));

  auto const listed = earlier_flow::read(flow.flow_ / "bundle.json");

  auto const without = [&](std::string_view from, std::string_view to) {
    auto       changed = listed;
    auto const at      = changed.find(from);
    REQUIRE(at != std::string::npos);
    changed.replace(at, from.size(), to);
    bench::write(flow.flow_ / "bundle.json", changed);
    auto const ran = space.cli(words("rehearse"));
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    return ran.err_;
  };
  CHECK(without(R"("id": "phase-*.agent")", R"("id": "phase-9.agent")").contains("not listed: step phase-0.agent-"));
  CHECK(without(R"("name": "start")", R"("name": "stop")").contains("not listed: gate start"));
  CHECK(without(R"("children": ["centurion-agent-call@5"])", R"("children": [])")
            .contains("not listed: child centurion-agent-call@5"));
  auto       more = listed;
  auto const at   = more.find(R"("children": ["centurion-agent-call@5"])");
  REQUIRE(at != std::string::npos);
  more.insert(at + std::string_view{R"("children": [)"}.size(), R"("other@1", )");
  bench::write(flow.flow_ / "bundle.json", more);
  auto const unreached = space.cli(words("rehearse"));
  INFO(unreached.out_ << unreached.err_);
  CHECK(unreached.code_ == 0);
  CHECK(unreached.out_.contains("not reached: child other@1"));
}

TEST_CASE("workflow rehearse asks for the cases it walks", "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  bench::write(space.root_ / "one" / "bundle.json", full_manifest("one"));
  bench::write(space.root_ / "one" / "main.lua", "workflow.complete(json.encode({}))");
  auto const ran = space.cli({"workflow", "rehearse", (space.root_ / "one").string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK(ran.err_.contains("rehearsal.json"));
}

TEST_CASE("a bundle that runs as a child is rehearsed with what its parent would hold", "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  auto const child = space.root_ / "one" / "agent-call";
  bench::write(child / "bundle.json", R"({"schema_version":2,"name":"agent-call","version":1,"entry":"main.lua",
"lua_version":"5.5","engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":true,
"required":{}},"authorized_principals":["local"],"purpose":"Makes one call.","requires":[],
"output_contract":{"required":{"outcome":"string"}},"needs":[],"pools":{},"options":{},
"steps":[{"id":"call","kind":"model"}],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[]})");
  bench::write(child / "main.lua", R"lua(local wf = require("centurion.workflow")
return wf.run_child(2))lua");
  auto const cases  = std::string{R"("cases":[{"name":"completes",
"input":{"vendor":"claude","model":"haiku","effort":"low","prompt":"x","max_budget_usd":1,"deadline_ms":600000}}]})"};
  auto const script = [&](std::string_view head) {
    bench::write(child / "rehearsal.json", std::format(R"({{"schema_version":1,{}{})", head, cases));
    auto const ran = space.cli({"workflow", "rehearse", child.string()});
    return ran;
  };

  auto const alone = script("");
  INFO(alone.out_ << alone.err_);
  CHECK(alone.code_ != 0);
  CHECK(alone.err_.contains("capability_not_granted"));
  auto const held = script(R"("holds":["agent.run"],)");
  INFO(held.out_ << held.err_);
  CHECK(held.code_ == 0);
  CHECK(held.out_.contains("held by the parent: agent.run"));
  auto const broken = script(R"("holds":"agent.run",)");
  CHECK(broken.code_ != 0);
  CHECK(broken.err_.contains("holds"));
}

namespace {

// A manifest with the fields a case sets; @p tail is the JSON members from `needs` on.
auto listed_manifest(std::string_view name, std::string_view lists) -> std::string {
  return std::format(R"({{"schema_version":2,"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5",
"engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},
"authorized_principals":["local"],"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},
"pools":{{}},"options":{{}},"effects":{{"writes":[],"never":[]}},"slots":[],{}}})",
                     name, lists);
}

constexpr auto no_lists = std::string_view{R"("needs":[],"steps":[],"gates":[],"children":[])"};
constexpr auto one_case = std::string_view{R"({"schema_version":1,"cases":[{"name":"runs"}]})"};

void write_bundle(fs::path const& at, std::string_view manifest, std::string_view source, std::string_view script = {}) {
  bench::write(at / "bundle.json", manifest);
  bench::write(at / "main.lua", source);
  if (!script.empty()) {
    bench::write(at / "rehearsal.json", script);
  }
}

auto contents(fs::path const& file) -> std::string {
  auto in = std::ifstream{file, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

auto replaced(std::string text, std::string_view from, std::string_view to) -> std::string {
  auto const at = text.find(from);
  REQUIRE(at != std::string::npos);
  return text.replace(at, from.size(), to);
}

auto earlier_manifest(std::string_view name, std::string_view more = {}) -> std::string {
  return std::format(R"({{"schema_version":1,"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5",
"engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},
"authorized_principals":["local"]{}}})",
                     name, more);
}

} // namespace

TEST_CASE("workflow convert keeps what a person wrote and adds what the rehearsal took", "[centurion][workflows][convert]") {
  auto const space = bench{};
  auto const at    = space.root_ / "one" / "kept";
  write_bundle(at, earlier_manifest("kept", R"(,
"purpose":"Written by a person.","requires":["git"],"output_contract":{"required":{"ok":"boolean"}},
"effects":{"writes":["nothing"],"never":["push"]},"options":{"fast":{"default":3,"min":1,"max":5}},
"steps":[{"id":"by-hand","kind":"exec"}],"children":["other@1"])"),
               R"lua(local wf = require("centurion.workflow")
workflow.sleep("x", 1)
workflow.activity("look", "centurion.store-read@1", json.encode({ record = "gate_answer" }))
wf.finish({ ok = true }))lua");
  auto const ran = space.cli({"workflow", "convert", at.string()});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const text = contents(at / "bundle.json");
  INFO(text);
  CHECK(text.contains("Written by a person."));
  CHECK(text.contains(R"("requires": ["git"])"));
  CHECK(text.contains(R"("ok": "boolean")"));
  CHECK(text.contains(R"("never": ["push"])"));
  CHECK(text.contains(R"("fast": {)"));
  CHECK(text.contains(R"("id": "by-hand")"));
  CHECK(text.contains(R"("id": "look")"));
  CHECK(text.contains(R"("children": ["other@1"])"));
  CHECK_FALSE(text.contains("TODO"));
  CHECK_FALSE(ran.out_.contains("TODO"));

  auto const both = space.root_ / "one" / "both";
  write_bundle(both, earlier_manifest("both", R"(,"needs":[],"grants":[])"), "workflow.complete(json.encode({}))");
  auto const before  = contents(both / "bundle.json");
  auto const refused = space.cli({"workflow", "convert", both.string()});
  CHECK(refused.code_ != 0);
  CHECK(refused.err_.contains("needs"));
  CHECK(refused.err_.contains("grants"));
  CHECK(contents(both / "bundle.json") == before);
}

TEST_CASE("workflow convert keeps the file a link and its mode, and writes over no other file",
          "[centurion][workflows][convert]") {
  auto const space = bench{};
  auto const at    = space.root_ / "one" / "linked";
  auto const real  = space.root_ / "elsewhere" / "manifest.json";
  bench::write(real, earlier_manifest("linked"));
  REQUIRE(::chmod(real.c_str(), 0600) == 0);
  fs::create_directories(at);
  fs::create_symlink(real, at / "bundle.json");
  bench::write(at / "main.lua", "workflow.complete(json.encode({}))");
  bench::write(at / "bundle.json.new", "mine");
  auto const ran = space.cli({"workflow", "convert", at.string()});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  CHECK(fs::is_symlink(at / "bundle.json"));
  CHECK(contents(real).contains(R"("schema_version": 2)"));
  CHECK(fs::status(real).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
  CHECK(contents(at / "bundle.json.new") == "mine");
  auto count = std::size_t{0};
  for (auto const& dir : {at, real.parent_path()}) {
    count += static_cast<std::size_t>(std::ranges::distance(fs::directory_iterator{dir}, fs::directory_iterator{}));
  }
  CHECK(count == 4); // bundle.json, main.lua, bundle.json.new and the linked file
}

TEST_CASE("workflow convert says where it joined steps under one id", "[centurion][workflows][convert]") {
  auto const space = bench{};
  auto const flows = space.root_ / "one";
  write_bundle(flows / "kid", listed_manifest("kid", no_lists), "workflow.complete(json.encode({}))");
  write_bundle(flows / "other", listed_manifest("other", no_lists), "workflow.complete(json.encode({}))");
  write_bundle(flows / "top", earlier_manifest("top"), R"lua(
workflow.child("stage-1", "kid@1", "{}")
workflow.child("stage-2", "other@1", "{}")
workflow.complete(json.encode({})))lua");
  auto const ran = space.cli({"workflow", "convert", (flows / "top").string()});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  CHECK(ran.out_.contains("step stage"));
  CHECK(ran.out_.contains("kid@1"));
  CHECK(ran.out_.contains("other@1"));
  auto const text = contents(flows / "top" / "bundle.json");
  INFO(text);
  CHECK_FALSE(text.contains(R"("bundle")"));
  bench::write(flows / "top" / "rehearsal.json", one_case);
  auto const rehearsed = space.cli({"workflow", "rehearse", (flows / "top").string()});
  INFO(rehearsed.out_ << rehearsed.err_);
  CHECK(rehearsed.err_.contains("purpose still says TODO"));
  CHECK_FALSE(rehearsed.err_.contains("listed"));
}

TEST_CASE("a rehearsal case that would not end is stopped and named", "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  auto const run   = [&](std::string_view name, std::string_view needs, std::string_view source) {
    auto const at = space.root_ / std::string{name} / std::string{name};
    write_bundle(at, listed_manifest(name, std::format(R"("needs":[{}],"steps":[],"gates":[],"children":["{}@1"])", needs, name)),
                 source, one_case);
    auto const began = std::chrono::steady_clock::now();
    auto const ran   = space.cli({"workflow", "rehearse", at.string()});
    INFO(name << ": " << ran.out_ << ran.err_.substr(0, 2000));
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{90});
    CHECK(ran.code_ != 0);
    CHECK(ran.err_.contains("case runs did not end after"));
  };
  SECTION("it starts itself without end") {
    run("spawns", "", R"lua(workflow.start("again", "spawns@1", "{}")
workflow.complete(json.encode({})))lua");
  }
  SECTION("it loops over activities") {
    run("acts", R"({"capability":"process.exec","limits":{}})", R"lua(local i = 0
while true do
  i = i + 1
  workflow.activity("a-" .. i, "centurion.check@1", "{}")
end)lua");
  }
  SECTION("it loops over a gate") {
    run("asks", R"({"capability":"store.put","limits":{}},{"capability":"store.read","limits":{}})",
        R"lua(local wf = require("centurion.workflow")
while true do
  wf.gate("again", "Again?")
end)lua");
  }
  SECTION("it sleeps without end") {
    run("sleeps", "", R"lua(local i = 0
while true do
  i = i + 1
  workflow.sleep("s-" .. i, 1000)
end)lua");
  }
}

TEST_CASE("an interrupted rehearsal removes its database", "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  auto const at    = space.root_ / "one" / "many";
  // Case after case, so that a database is being made at the moment of the interrupt.
  auto script = std::string{R"({"schema_version":1,"cases":[{"name":"case 0"})"};
  for (auto index = 1; index < 2000; ++index) {
    script += std::format(R"(,{{"name":"case {}"}})", index);
  }
  write_bundle(at, listed_manifest("many", no_lists), "workflow.complete(json.encode({}))", script + "]}");
  auto const temporary = space.root_ / "tmp";
  fs::create_directories(temporary);
  auto words =
      std::vector<std::string>{CENTURION_BIN, "--database", space.base_.database_.path_, "workflow", "rehearse", at.string()};
  auto argv = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  auto const before =
      std::optional<std::string>{std::getenv("TMPDIR") ? std::optional<std::string>{std::getenv("TMPDIR")} : std::nullopt};
  ::setenv("TMPDIR", temporary.c_str(), 1);
  auto actions = ::posix_spawn_file_actions_t{};
  REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
  REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) == 0);
  REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0);
  auto       child   = ::pid_t{};
  auto const spawned = ::posix_spawn(&child, CENTURION_BIN, &actions, nullptr, argv.data(), environ);
  ::posix_spawn_file_actions_destroy(&actions);
  before ? ::setenv("TMPDIR", before->c_str(), 1) : ::unsetenv("TMPDIR");
  REQUIRE(spawned == 0);
  auto const made = [&] {
    return std::ranges::any_of(fs::directory_iterator{temporary}, [](fs::directory_entry const& entry) {
      auto status = std::error_code{};
      return fs::exists(entry.path() / "case-3.db", status);
    });
  };
  for (auto tries = 0; tries < 1000 && !made(); ++tries) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  CHECK(made());
  CHECK(::kill(child, SIGINT) == 0);
  auto status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  CHECK(WIFSIGNALED(status));
  CHECK(fs::is_empty(temporary));
}

TEST_CASE("workflow rehearse compares each step's kind and bundle and each gate's kind", "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  auto const flows = space.root_ / "one";
  write_bundle(flows / "kid", listed_manifest("kid", no_lists), "workflow.complete(json.encode({}))");
  auto const lists = std::string{
      R"("needs":[{"capability":"store.put","limits":{}},{"capability":"store.read","limits":{}}],
"steps":[{"id":"look","kind":"activity"},{"id":"stage","kind":"child","bundle":"kid@1"}],
"gates":[{"name":"go","kind":"approval","shows":[]}],"children":["kid@1"])"};
  auto const source   = std::string_view{R"lua(local wf = require("centurion.workflow")
wf.gate("go", "Go?")
workflow.activity("look", "centurion.store-read@1", json.encode({ record = "gate_answer" }))
workflow.child("stage", "kid@1", "{}")
wf.finish({ ok = true }))lua"};
  auto const rehearse = [&](std::string const& with) {
    write_bundle(flows / "top", listed_manifest("top", with), source, one_case);
    return space.cli({"workflow", "rehearse", (flows / "top").string()});
  };
  auto const agreed = rehearse(lists);
  INFO(agreed.out_ << agreed.err_);
  REQUIRE(agreed.code_ == 0);
  auto const wrong = [&](std::string_view from, std::string_view to, std::string_view said) {
    auto const ran = rehearse(replaced(lists, from, to));
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.err_.contains(said));
  };
  wrong(R"("id":"look","kind":"activity")", R"("id":"look","kind":"model")", "step look is activity, listed as model");
  wrong(R"("kind":"child","bundle":"kid@1")", R"("kind":"child","bundle":"other@9")",
        "step stage starts kid@1, listed as other@9");
  wrong(R"("kind":"approval")", R"("kind":"question")", "gate go is approval, listed as question");
  auto const open = rehearse(replaced(lists, R"(,"bundle":"kid@1")", ""));
  CHECK(open.code_ == 0);
}

TEST_CASE("workflow rehearse reports what install would refuse", "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  auto const at    = space.root_ / "one" / "bad";
  write_bundle(at, listed_manifest("bad", R"("needs":[],"steps":[{"id":"a"}],"gates":[],"children":["nope"])"),
               "workflow.complete(json.encode({}))", one_case);
  auto const ran = space.cli({"workflow", "rehearse", at.string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK(ran.out_.contains("case runs: completed"));
  CHECK(ran.err_.contains("kind"));
  bench::write(at / "bundle.json", replaced(listed_manifest("bad", no_lists), "A test workflow.", "TODO"));
  auto const unfilled = space.cli({"workflow", "rehearse", at.string()});
  INFO(unfilled.out_ << unfilled.err_);
  CHECK(unfilled.code_ != 0);
  CHECK(unfilled.err_.contains("purpose still says TODO"));
}

TEST_CASE("a word TODO inside a filled field is not an unfilled field", "[centurion][workflows]") {
  auto const space = bench{};
  auto const at    = space.root_ / "one" / "states";
  write_bundle(at,
               replaced(listed_manifest("states", no_lists), R"("output_contract":{"required":{}})",
                        R"("output_contract":{"required":{"state":{"type":"string","enum":["TODO","DONE"]}}})"),
               "workflow.complete(json.encode({ state = \"TODO\" }))");
  CHECK(folders::unfilled_fields(contents(at / "bundle.json")).empty());
  CHECK(folders::unfilled_fields(R"({"purpose":"TODO","requires":["TODO"]})") == std::vector<std::string>{"purpose"});
}

TEST_CASE("a start is refused when a child the workflow lists cannot be installed", "[centurion][workflows]") {
  auto const space = bench{};
  auto const acme  = space.folder("acme", "acme");
  write_bundle(acme / "top", listed_manifest("top", R"("needs":[],"steps":[],"gates":[],"children":["acme/kid@1"])"),
               R"lua(workflow.complete(workflow.child("k", "acme/kid@1", "{}")))lua");
  write_bundle(acme / "kid", earlier_manifest("kid"), "workflow.complete(json.encode({}))");
  write_bundle(acme / "stray", earlier_manifest("stray"), "workflow.complete(json.encode({}))");
  space.settings(bench::entry("acme", acme));
  auto const refused = space.start("acme/top");
  INFO(refused.out_ << refused.err_);
  CHECK(refused.code_ != 0);
  CHECK(refused.err_.contains("acme/kid"));
  CHECK(refused.err_.contains("centurion workflow convert"));
  CHECK_FALSE(refused.out_.contains("\"status\""));
  write_bundle(acme / "kid", listed_manifest("kid", no_lists), "workflow.complete(json.encode({}))");
  auto const started = space.start("acme/top");
  INFO(started.out_ << started.err_);
  CHECK(started.code_ == 0);
  CHECK(started.err_.contains("warning: not installed: acme/stray"));
}

TEST_CASE("a rehearsal answers from its script", "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  auto const flows = space.folder("acme", "acme");
  auto const lists = std::string_view{
      R"("needs":[{"capability":"process.exec","limits":{}},{"capability":"store.put","limits":{}},
{"capability":"store.read","limits":{}}],
"steps":[{"id":"check","kind":"exec","repeats":"each time"}],
"gates":[{"name":"pick","kind":"question","shows":[]},{"name":"go","kind":"approval","shows":[]}],"children":[])"};
  write_bundle(flows / "answers", listed_manifest("answers", lists), R"lua(local wf = require("centurion.workflow")
local first = json.decode(workflow.activity("check-1", "centurion.check@1", "{}"))
local second = json.decode(workflow.activity("check-2", "centurion.check@1", "{}"))
local third = json.decode(workflow.activity("check-3", "centurion.check@1", "{}"))
assert(first.passed == false and second.passed == true and third.passed == true)
assert(first.stdout.text == "scripted" and first.stdout.truncated == false)
local body, failure = workflow.try_activity("check-4", "centurion.check@1", "{}")
assert(body == nil and json.decode(failure).code == "broken")
workflow.sleep("wait", 3600000)
local colour = wf.ask("pick", "Which?", { choices = { "red", "blue" } })
local text = wf.ask("pick", "Why?")
local ok, answer = wf.gate("go", "Go?", { revise = true })
assert(colour == "blue" and text == "because" and ok == false and answer.decision == "revise")
wf.finish({ ok = true }))lua",
               R"({"schema_version":1,"cases":[{"name":"scripted",
"answers":{"check-1":{"result":{"passed":false,"stdout":{"text":"scripted"}}},"check-4":{"fail":{"code":"broken"}}},
"gates":{"pi*":["blue","because"],"go":"revise"}}]})");
  auto const ran = space.cli({"workflow", "rehearse", (flows / "answers").string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  CHECK(ran.out_.contains("case scripted: completed"));
}

TEST_CASE("a result that is not an object is said plainly by rehearse and convert", "[centurion][workflows][rehearsal]") {
  auto const space  = bench{};
  auto const at     = space.root_ / "one" / "list";
  auto const source = std::string_view{R"lua(workflow.complete(json.encode(json.array({ "a" }))))lua"};
  write_bundle(at, listed_manifest("list", no_lists), source, one_case);
  auto const rehearsed = space.cli({"workflow", "rehearse", at.string()});
  INFO(rehearsed.out_ << rehearsed.err_);
  CHECK(rehearsed.code_ != 0);
  CHECK(rehearsed.err_.contains("json.encode({ result = value })"));
  bench::write(at / "bundle.json", earlier_manifest("list"));
  auto const converted = space.cli({"workflow", "convert", at.string()});
  INFO(converted.out_ << converted.err_);
  CHECK(converted.err_.contains("json.encode({ result = value })"));
}

TEST_CASE("eval --new names the command that converts an earlier bundle", "[centurion][workflows][eval]") {
  auto const space = bench{};
  auto const at    = space.root_ / "one" / "old";
  write_bundle(at, earlier_manifest("old"), "workflow.complete(json.encode({}))");
  auto const ran = space.cli({"eval", "--new", at.string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK(ran.err_.contains("centurion workflow convert"));
}

TEST_CASE("workflow rehearse fails a case that leaves a scripted answer unused, or ends with another code",
          "[centurion][workflows][rehearsal]") {
  auto const space = bench{};
  auto const at    = space.root_ / "one" / "answers";
  auto const lists = std::string_view{
      R"("needs":[{"capability":"process.exec","limits":{}},{"capability":"store.put","limits":{}},
{"capability":"store.read","limits":{}}],"steps":[{"id":"check","kind":"exec"}],
"gates":[{"name":"go","kind":"approval","shows":[]}],"children":[])"};
  auto const source   = std::string_view{R"lua(local wf = require("centurion.workflow")
local reply = json.decode(workflow.activity("check", "centurion.check@1", "{}"))
if not reply.passed then
  wf.fail("check_failed", "the check failed")
end
wf.gate("go", "Go?")
wf.finish({ ok = true }))lua"};
  auto const rehearse = [&](std::string_view cases) {
    write_bundle(at, listed_manifest("answers", lists), source, std::format(R"({{"schema_version":1,"cases":[{}]}})", cases));
    auto const ran = space.cli({"workflow", "rehearse", at.string()});
    return ran;
  };
  auto const fails = [&](std::string_view cases, std::string_view said) {
    auto const ran = rehearse(cases);
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.err_.contains(said));
  };
  auto const good = rehearse(R"({"name":"fails","ends":"failed","code":"check_failed",
"answers":{"check":{"result":{"passed":false}}}},{"name":"passes","answers":{"check":{"result":{"passed":true}}}})");
  INFO(good.out_ << good.err_);
  CHECK(good.code_ == 0);
  fails(R"({"name":"mistyped","answers":{"chek":{"result":{"passed":false}}}})", "case mistyped leaves answers.chek unused");
  fails(R"({"name":"long","answers":{"check":[{"result":{}},{"result":{}}]}})", "case long leaves answers.check unused");
  fails(R"({"name":"gate","gates":{"gone":"reject"}})", "case gate leaves gates.gone unused");
  fails(R"({"name":"other","ends":"failed","code":"push_failed","answers":{"check":{"result":{"passed":false}}}})",
        "case other ended with code check_failed, not push_failed");
  fails(R"({"name":"odd","code":"check_failed"})", "code");
}

TEST_CASE("an unknown key of a contract is refused with what to do", "[centurion][workflows][convert]") {
  auto const space = bench{};
  auto const at    = space.root_ / "one" / "optional";
  write_bundle(at, replaced(earlier_manifest("optional"), R"("required":{})", R"("required":{},"optional":{})"),
               "workflow.complete(json.encode({}))");
  auto const ran = space.cli({"workflow", "convert", at.string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK(ran.err_.contains("input contract has an unknown key 'optional'"));
  CHECK(ran.err_.contains("remove it; a contract has only schema_version, additional_properties and required"));
}
