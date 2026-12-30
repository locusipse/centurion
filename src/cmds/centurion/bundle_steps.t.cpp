// A bundle's own Lua step through `centurion`: it runs wherever Centurion runs the bundle, the rehearsal and
// `script check` treat its file as a step, and what a start asks approval for covers it. With it, a list a start's input
// gives for the programs of a grant.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.host;
import centurion.capabilities.agent_run;
import centurion.process.install;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace json   = centurion::engine::json;
namespace fs     = std::filesystem;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

// A temporary home with a folder of bundles, and `centurion` over a database in it, built as the binary builds it: the
// process install applied and a start held for what the list of folders and programs does not hold.
class bench {
  fs::path                         _root;
  std::optional<std::string>       _home;
  engine::async::thread_executor   _executor;
  engine::runtime::runtime_options _options;

public:
  explicit bench() {
    auto pattern = (fs::temp_directory_path() / "centurion-steps-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    fs::create_directories(_root / "home");
    fs::create_directories(_root / "work");
    if (auto const* value = std::getenv("CENTURION_HOME")) {
      _home = value;
    }
    ::setenv("CENTURION_HOME", (_root / "home").c_str(), 1);
    auto extensions = centurion::host::make_extensions(_executor);
    REQUIRE(extensions.has_value());
    _options = centurion::host::runtime_options(_root / "centurion.db", *extensions);
    auto installed =
        centurion::process::install(**extensions, _options,
                                    {.worktree_for_root_run_ = centurion::host::worktree_resolver(
                                         centurion::capabilities::agent_run::options{.worktrees_root_ = _root / "worktrees"})});
    REQUIRE(installed.has_value());
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    _home ? ::setenv("CENTURION_HOME", _home->c_str(), 1) : ::unsetenv("CENTURION_HOME");
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto root() const -> fs::path const& {
    return _root;
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", (_root / "centurion.db").string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(_options, engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  auto install(fs::path const& bundle) const -> void {
    auto const done = cli({"bundle", "install", bundle.string()});
    INFO(done.out_ << done.err_);
    REQUIRE(done.code_ == 0);
  }

  [[nodiscard]] auto start(std::string const& name, std::string const& input) const -> outcome {
    return cli({"--json", "run", "start", name, "--input", input, "--wait", "--timeout", "60", "--local"});
  }

  // What the held start of @p run asks, with nobody there to answer.
  [[nodiscard]] auto question(std::string const& run) const -> std::string {
    auto asked = std::string{};
    app::set_approval_prompt([&asked](std::ostream&, std::string_view text) -> std::optional<std::string> {
      asked = text;
      return std::nullopt;
    });
    static_cast<void>(cli({"gate", "approve", run, "--local"}));
    app::set_approval_prompt({});
    return asked;
  }

  auto approve(std::string const& run) const -> void {
    app::set_approval_prompt([](std::ostream&, std::string_view) -> std::optional<std::string> { return "yes"; });
    auto const done = cli({"gate", "approve", run, "--local"});
    app::set_approval_prompt({});
    INFO(done.out_ << done.err_);
    REQUIRE(done.code_ == 0);
  }
};

auto text_at(std::string const& text, std::string_view pointer) -> std::string {
  auto const document = json::document::parse(text);
  INFO(text);
  REQUIRE(document.has_value());
  auto const found = document->root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string_view>(); });
  return std::string{found.value_or("")};
}

constexpr auto rank_main = std::string_view{R"lua(local ranked = workflow.activity("rank", "rank", workflow.input())
return workflow.complete(ranked)
)lua"};
constexpr auto rank_step = std::string_view{R"lua(return { doubled = input.n * 2 })lua"};

struct bundle_spec {
  std::string name_{"ranked"};
  int         version_{1};
  std::string needs_{"[]"};
  std::string input_{R"({"n":"number"})"};
  std::string steps_{R"([{"id":"rank","kind":"activity"}])"};
  std::string main_{rank_main};
  std::string step_{rank_step};
};

auto manifest_of(bundle_spec const& spec) -> std::string {
  return std::format(
      R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},)"
      R"("options":{{}},"steps":{},"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},)"
      R"("name":"{}","version":{},"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v15",)"
      R"("input_contract":{{"schema_version":1,"additional_properties":false,"required":{}}},)"
      R"("authorized_principals":["local"],"needs":{},)"
      R"("activities":[{{"name":"rank","module":"steps.rank","surface":"lua-5.5-activity-v2"}}]}})",
      spec.steps_, spec.name_, spec.version_, spec.input_, spec.needs_);
}

auto write_bundle(fs::path const& folder, bundle_spec const& spec = {}) -> fs::path {
  auto const at = folder / spec.name_;
  write(at / "bundle.json", manifest_of(spec));
  write(at / "main.lua", spec.main_);
  write(at / "steps" / "rank.lua", spec.step_);
  return at;
}

// A `process.exec` grant in the bench's folder whose programs the start's input gives.
auto programs_needs(bench const& space) -> std::string {
  return std::format(R"([{{"capability":"process.exec","limits":{{"worktree":"{}","programs":{{"from_input":"programs"}},)"
                     R"("max_deadline_ms":60000,"max_output_bytes":65536}}}}])",
                     (space.root() / "work").string());
}

auto listing(bench const& space) -> bundle_spec {
  return {.name_  = "listing",
          .needs_ = programs_needs(space),
          .input_ = R"({"programs":"array"})",
          .steps_ = "[]",
          .main_  = R"lua(return workflow.complete(json.encode({ done = true })))lua"};
}

auto programs(std::vector<std::string> const& paths) -> std::string {
  auto out = std::string{};
  for (auto const& path : paths) {
    out += std::format(R"({}"{}")", out.empty() ? "" : ",", path);
  }
  return std::format(R"({{"programs":[{}]}})", out);
}

} // namespace

TEST_CASE("a bundle's own step runs when Centurion runs the bundle", "[centurion][bundle_step]") {
  auto const space = bench{};
  space.install(write_bundle(space.root() / "flows"));
  auto const ran = space.start("ranked", R"({"n":3})");
  INFO(ran.out_ << ran.err_);
  CHECK(text_at(ran.out_, "/status") == "completed");
  CHECK(ran.out_.contains(R"("doubled":6)"));
}

TEST_CASE("workflow rehearse runs a step that calls no capability", "[centurion][bundle_step][rehearsal]") {
  auto const space = bench{};
  auto const at = write_bundle(space.root() / "flows",
                               {.main_ = R"lua(local ranked = json.decode(workflow.activity("rank", "rank", workflow.input()))
assert(ranked.doubled == 10, "the step's rule did not run")
return workflow.complete(json.encode(ranked)))lua"});
  write(at / "rehearsal.json", R"({"schema_version":1,"cases":[{"name":"five","input":{"n":5}}]})");
  auto const ran = space.cli({"workflow", "rehearse", at.string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  CHECK(ran.out_.contains("case five: completed"));
}

TEST_CASE("workflow rehearse answers a step that calls a capability from the script", "[centurion][bundle_step][rehearsal]") {
  auto const space = bench{};
  auto const at    = write_bundle(space.root() / "flows",
                                  {.main_ = R"lua(local ranked = json.decode(workflow.activity("rank", "rank", workflow.input()))
assert(ranked.doubled == 42, "the script's answer was not given")
return workflow.complete(json.encode(ranked)))lua",
                                   .step_ = R"lua(local seen = capability.call("look", "workspace.read", { path = "a" })
return { doubled = seen })lua"});
  write(at / "rehearsal.json",
        R"({"schema_version":1,"cases":[{"name":"scripted","input":{"n":5},"answers":{"rank":{"result":{"doubled":42}}}}]})");
  auto const ran = space.cli({"workflow", "rehearse", at.string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  CHECK(ran.out_.contains("case scripted: completed"));
}

TEST_CASE("workflow rehearse finds a step's capability call by itself", "[centurion][bundle_step][rehearsal]") {
  auto const space = bench{};
  // The call is in a module the step requires, and the script answers nothing: the default, an empty object, is given.
  auto const at =
      write_bundle(space.root() / "flows", {.main_ = R"lua(local ranked = workflow.activity("rank", "rank", workflow.input())
assert(ranked == "{}", ranked)
return workflow.complete(ranked))lua",
                                            .step_ = R"lua(return require("steps.look")())lua"});
  write(at / "steps" / "look.lua",
        R"lua(return function() return { seen = capability.call("look", "workspace.read", { path = "a" }) } end)lua");
  write(at / "rehearsal.json", R"({"schema_version":1,"cases":[{"name":"unscripted","input":{"n":5}}]})");
  auto const ran = space.cli({"workflow", "rehearse", at.string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  CHECK(ran.out_.contains("case unscripted: completed"));
}

TEST_CASE("workflow rehearse knows a step by its bundle, not by its name", "[centurion][bundle_step][rehearsal]") {
  auto const space = bench{};
  auto const at    = write_bundle(space.root() / "flows", {.name_ = "mine", .step_ = R"lua(error("the rule is broken"))lua"});
  write(at / "rehearsal.json", R"({"schema_version":1,"cases":[{"name":"five","input":{"n":5}}]})");
  // A bundle beside it, which `mine` never starts, has a step of the same name that calls a capability.
  write_bundle(space.root() / "flows",
               {.name_ = "unrelated", .step_ = R"lua(return { now = capability.call("now", "clock", {}) })lua"});
  auto const ran = space.cli({"workflow", "rehearse", at.string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK(ran.err_.contains("the rule is broken"));
}

TEST_CASE("a step that asks for a model or publishes fails its rehearsal, and script check says so",
          "[centurion][bundle_step][rehearsal][script_check]") {
  auto const space = bench{};
  for (auto const* name : {"turn.call", "agent.run", "git.publish"}) {
    INFO(name);
    auto const at = write_bundle(space.root() / name,
                                 {.step_ = std::format(R"lua(return {{ got = capability.call("ask", "{}", {{}}) }})lua", name)});
    // A scripted answer would hide what a real run does.
    write(at / "rehearsal.json",
          R"({"schema_version":1,"cases":[{"name":"asks","input":{"n":5},"answers":{"rank":{"result":{"got":1}}}}]})");
    auto const ran = space.cli({"workflow", "rehearse", at.string()});
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.err_.contains("not_in_bundle_step"));
    CHECK(ran.err_.contains(std::format("{} can't be called from a bundle's own step today", name)));
    auto const checked = space.cli({"script", "check", (at / "steps" / "rank.lua").string(), "--engine-version", "lua-5.5-v15"});
    INFO(checked.out_ << checked.err_);
    CHECK(checked.code_ == 0);
    CHECK(checked.err_.contains(std::format("warning: it names {}", name)));
  }
  // A comment that names one says nothing.
  auto const quiet   = write_bundle(space.root() / "quiet", {.step_ = "-- not \"turn.call\"\nreturn { doubled = input.n * 2 }"});
  auto const checked = space.cli({"script", "check", (quiet / "steps" / "rank.lua").string(), "--engine-version", "lua-5.5-v15"});
  CHECK_FALSE(checked.err_.contains("warning"));
}

TEST_CASE("workflow convert keeps the activities of an earlier manifest", "[centurion][bundle_step][convert]") {
  auto const space = bench{};
  auto const at    = write_bundle(space.root() / "flows");
  write(at / "bundle.json",
        R"({"schema_version":1,"name":"ranked","version":1,"entry":"main.lua","lua_version":"5.5",)"
        R"("engine_version":"lua-5.5-v15","input_contract":{"schema_version":1,"additional_properties":false,)"
        R"("required":{"n":"number"}},"authorized_principals":["local"],)"
        R"("activities":[{"name":"rank","module":"steps.rank","surface":"lua-5.5-activity-v2"}]})");
  auto const ran = space.cli({"workflow", "convert", at.string()});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  auto in   = std::ifstream{at / "bundle.json", std::ios::binary};
  auto text = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  INFO(text);
  CHECK(text.contains(R"("module": "steps.rank")"));
  CHECK(text.contains(R"("kind": "activity")"));
}

TEST_CASE("script check reads a bundle's step as a step", "[centurion][bundle_step][script_check]") {
  auto const space = bench{};
  auto const at    = write_bundle(space.root() / "flows");
  auto const step  = (at / "steps" / "rank.lua").string();
  auto const check = [&] { return space.cli({"script", "check", step, "--engine-version", "lua-5.5-v15"}); };
  auto const good  = check();
  INFO(good.out_ << good.err_);
  CHECK(good.code_ == 0);
  CHECK(good.out_.contains("step rank of ranked: parses"));
  write(step, "local x = 1\nreturn {");
  auto const broken = check();
  INFO(broken.out_ << broken.err_);
  CHECK(broken.code_ != 0);
  CHECK(broken.err_.contains("steps.rank:2:"));
  // The entry is still checked as a workflow.
  auto const entry = space.cli({"script", "check", (at / "main.lua").string(), "--engine-version", "lua-5.5-v15"});
  CHECK(entry.out_.contains("first evaluation"));
}

TEST_CASE("one byte changed in a step's file asks for approval again", "[centurion][bundle_step][grant_list]") {
  auto const space  = bench{};
  auto const needs  = std::format(R"([{{"capability":"process.exec","limits":{{"worktree":"{}","programs":["/bin/ls"],)"
                                  R"("max_deadline_ms":60000,"max_output_bytes":65536}}}}])",
                                  (space.root() / "work").string());
  auto const first  = write_bundle(space.root() / "one", {.needs_ = needs});
  auto const next   = write_bundle(space.root() / "two", {.needs_ = needs, .step_ = "return { doubled = input.n * 3 }"});
  auto const digest = [&](fs::path const& at) {
    auto const read = space.cli({"--json", "workflow", "digest", at.string()});
    INFO(read.out_ << read.err_);
    return text_at(read.out_, "/workflows/0/content_sha256");
  };
  CHECK_FALSE(digest(first).empty());
  CHECK(digest(first) != digest(next));

  space.install(first);
  auto const held = space.start("ranked", R"({"n":1})");
  INFO(held.out_ << held.err_);
  REQUIRE(text_at(held.out_, "/status") == "waiting_user");
  space.approve(text_at(held.out_, "/id"));
  CHECK(text_at(space.start("ranked", R"({"n":1})").out_, "/status") == "completed");

  // The same version with that file changed, on a database that does not hold the first form: the list still does.
  auto const other = bench{};
  auto const list  = space.root() / "home" / "config.toml";
  fs::copy_file(list, other.root() / "home" / "config.toml");
  ::setenv("CENTURION_HOME", (other.root() / "home").c_str(), 1);
  other.install(next);
  auto const again = other.start("ranked", R"({"n":1})");
  INFO(again.out_ << again.err_);
  CHECK(text_at(again.out_, "/status") == "waiting_user");
}

TEST_CASE("each program a start's input lists is approved", "[centurion][grant_list][blanks]") {
  auto const space = bench{};
  auto const at    = write_bundle(space.root() / "flows", listing(space));
  // The unfilled manifest has a digest and installs.
  auto const read = space.cli({"--json", "workflow", "digest", at.string()});
  INFO(read.out_ << read.err_);
  CHECK(read.code_ == 0);
  CHECK_FALSE(text_at(read.out_, "/workflows/0/content_sha256").empty());
  space.install(at);

  auto const begin  = [&](std::vector<std::string> const& paths) { return space.start("listing", programs(paths)); };
  auto const status = [&](std::vector<std::string> const& paths) { return text_at(begin(paths).out_, "/status"); };

  auto const one = begin({"/bin/ls"});
  REQUIRE(text_at(one.out_, "/status") == "waiting_user");
  auto const asked = space.question(text_at(one.out_, "/id"));
  CHECK(asked.contains("/bin/ls"));
  space.approve(text_at(one.out_, "/id"));
  CHECK(status({"/bin/ls"}) == "completed");

  // A program named twice is refused, as it is in a written list.
  auto const twice = begin({"/bin/cat", "/bin/cat"});
  CHECK(twice.code_ != 0);
  CHECK(twice.err_.contains("is listed twice"));

  // Several: only what the list lacks is asked for.
  auto const several = begin({"/bin/ls", "/bin/cat", "/bin/echo"});
  INFO(several.out_ << several.err_);
  REQUIRE(text_at(several.out_, "/status") == "waiting_user");
  auto const more = space.question(text_at(several.out_, "/id"));
  CHECK_FALSE(more.contains("/bin/ls"));
  CHECK(more.contains("/bin/cat"));
  CHECK(more.contains("/bin/echo"));
  space.approve(text_at(several.out_, "/id"));

  // The order changed: nothing is asked.
  CHECK(status({"/bin/echo", "/bin/cat", "/bin/ls"}) == "completed");

  // One program more: asked for that one only.
  auto const added = begin({"/bin/echo", "/bin/cat", "/bin/ls", "/bin/pwd"});
  REQUIRE(text_at(added.out_, "/status") == "waiting_user");
  auto const last = space.question(text_at(added.out_, "/id"));
  CHECK(last.contains("/bin/pwd"));
  CHECK_FALSE(last.contains("/bin/cat"));

  // The question shows the file a path leads to, and the path as it was given.
  fs::create_symlink("/bin/date", space.root() / "now");
  auto const linked = begin({(space.root() / "now").string()});
  REQUIRE(text_at(linked.out_, "/status") == "waiting_user");
  auto const through = space.question(text_at(linked.out_, "/id"));
  CHECK(through.contains("to run the program     /bin/date"));
  CHECK(through.contains(std::format("the grant names it {}", (space.root() / "now").string())));

  // More than one question holds is added to the list by hand.
  auto many = std::vector<std::string>{};
  for (auto const& each : fs::directory_iterator{"/usr/bin"}) {
    if (each.is_regular_file() && !each.is_symlink() && many.size() < 33) {
      many.push_back(each.path().string());
    }
  }
  REQUIRE(many.size() == 33);
  auto const crowd = begin(many);
  INFO(crowd.out_ << crowd.err_);
  CHECK((crowd.out_ + crowd.err_).contains("by hand"));

  auto const missing = begin({"/bin/ls", (space.root() / "absent").string()});
  INFO(missing.out_ << missing.err_);
  CHECK(missing.code_ != 0);
  CHECK((missing.out_ + missing.err_).contains("does not exist"));
}

// A list can't be an item of a list, and a manifest grants a capability once: a bundle that always runs one program and
// also a project's own takes the whole list from its caller, which puts that program in it. A project without programs of
// its own then gives a list of that one, not an empty list.
TEST_CASE("a fixed program and a project's own are one list the caller gives", "[centurion][grant_list][blanks]") {
  auto const space = bench{};
  auto const grant = [&](std::string_view programs_json) {
    return std::format(R"({{"capability":"process.exec","limits":{{"worktree":"{}","programs":{},)"
                       R"("max_deadline_ms":60000,"max_output_bytes":65536}}}})",
                       (space.root() / "work").string(), programs_json);
  };
  auto spec        = listing(space);
  spec.needs_      = "[" + grant(R"(["/bin/sh",{"from_input":"programs"}])") + "]";
  auto const mixed = space.cli({"bundle", "install", write_bundle(space.root() / "mixed", spec).string()});
  CHECK(mixed.code_ != 0);
  CHECK(mixed.err_.contains("can't be an item of an array"));
  spec.needs_      = "[" + grant(R"(["/bin/sh"])") + "," + grant(R"({"from_input":"programs"})") + "]";
  auto const twice = space.cli({"bundle", "install", write_bundle(space.root() / "twice", spec).string()});
  CHECK(twice.code_ != 0);
  CHECK(twice.err_.contains("granted twice"));

  space.install(write_bundle(space.root() / "flows", listing(space)));
  auto const alone = space.start("listing", programs({"/bin/sh"}));
  INFO(alone.out_ << alone.err_);
  CHECK(text_at(alone.out_, "/status") == "waiting_user");
  CHECK(space.start("listing", programs({})).code_ != 0);
}

TEST_CASE("a start's input fills no part of a grant that its approval does not show", "[centurion][grant_list][blanks]") {
  auto const space   = bench{};
  auto const work    = (space.root() / "work").string();
  auto       made    = 0;
  auto const install = [&](std::string const& needs, std::string const& type) {
    auto const spec = bundle_spec{.name_  = std::format("blank{}", ++made),
                                  .needs_ = needs,
                                  .input_ = std::format(R"({{"given":"{}"}})", type),
                                  .steps_ = "[]",
                                  .main_  = R"lua(return workflow.complete(json.encode({ done = true })))lua"};
    return space.cli({"bundle", "install", write_bundle(space.root() / spec.name_, spec).string()});
  };
  auto const exec = [&](std::string_view programs_json, std::string_view more) {
    return std::format(R"([{{"capability":"process.exec","limits":{{"worktree":"{}","programs":{},{})"
                       R"("max_deadline_ms":60000,"max_output_bytes":65536}}}}])",
                       work, programs_json, more);
  };
  auto const agent = [&](std::string_view member) {
    return std::format(R"([{{"capability":"agent.run","limits":{{"repository":"{}",{}}}}}])", work, member);
  };
  auto const refused = [](outcome const& done, std::string_view where, std::string_view why) {
    INFO(done.out_ << done.err_);
    CHECK(done.code_ != 0);
    CHECK(done.err_.contains(where));
    CHECK(done.err_.contains(why));
  };
  constexpr auto only_programs = "only as the programs of process.exec";
  constexpr auto not_shown     = "the approval question does not show";

  refused(install(exec(R"(["/bin/ls"])", R"("env":{"pass":{"from_input":"given"}},)"), "array"), "needs[0].limits.env.pass",
          only_programs);
  refused(install(agent(R"("tools":{"from_input":"given"})"), "array"), "needs[0].limits.tools", only_programs);
  refused(install(agent(R"("models":{"from_input":"given"})"), "array"), "needs[0].limits.models", only_programs);
  refused(install(exec(R"(["/bin/ls"])", R"("env":{"pass":["LANG",{"from_input":"given"}]},)"), "string"),
          "needs[0].limits.env.pass[1]", not_shown);
  refused(install(agent(R"("tools":["Read",{"from_input":"given"}])"), "string"), "needs[0].limits.tools[1]", not_shown);
  // A program the start names, as a list or one by one, is shown and asked about.
  auto const listed = install(exec(R"({"from_input":"given"})", ""), "array");
  INFO(listed.err_);
  CHECK(listed.code_ == 0);
  auto const one = install(exec(R"([{"from_input":"given"}])", ""), "string");
  INFO(one.err_);
  CHECK(one.code_ == 0);
}
