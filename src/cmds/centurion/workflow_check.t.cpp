// `workflow changes` and `workflow check`: folders and configured folders, the answers and the exit codes.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.runtime;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

// A home of its own, with folders beside it.
struct bench {
  fs::path root_ =
      fs::temp_directory_path() / std::format("centurion-check-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  fs::path                   home_ = root_ / "home";
  std::optional<std::string> before_;

  bench() {
    fs::create_directories(home_);
    if (auto const* value = std::getenv("CENTURION_HOME")) {
      before_ = value;
    }
    ::setenv("CENTURION_HOME", home_.c_str(), 1);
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

  static auto bundle(fs::path const& folder, std::string_view name, std::string_view lua, std::string_view needs = {},
                     std::string_view required = {}) -> fs::path {
    write(folder / name / "bundle.json", std::format(R"({{"schema_version":2,"name":"{}","version":1,"purpose":"p",
            "requires":["r"],"effects":{{"writes":[],"never":[]}},"entry":"main.lua","lua_version":"5.5",
            "engine_version":"lua-5.5-v13",
            "input_contract":{{"schema_version":1,"additional_properties":true,"required":{{{}}}}},
            "output_contract":{{"required":{{}}}},"authorized_principals":["local"],"needs":[{}],"pools":{{}},"options":{{}},
            "steps":[],"gates":[],"children":[],"slots":[]}})",
                                                     name, required, needs));
    write(folder / name / "main.lua", lua);
    return folder / name;
  }

  auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), "centurion");
    auto base        = engine::runtime::runtime_options{};
    base.database_   = {.path_ = (root_ / "centurion.db").string()};
    auto application = app::make_application(base, engine::commands::daemon_mode::join);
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
};

constexpr auto uses_one = R"(return workflow.activity("a", "centurion.agent@1", "{}"))";
constexpr auto removal  = R"({"schema_version":1,"entries":[
  {"tool":"centurion.agent@1","kind":"activity","change":"removed","in":"0.1.0","replaced_by":["centurion.agent@2"],
   "must_change":true,"what":"Version 1 is gone."}]})";

} // namespace

TEST_CASE("workflow changes prints the list this program was built with and opens no database", "[tool_changes]") {
  auto const at   = bench{};
  auto const text = at.cli({"workflow", "changes"});
  CHECK(text.code_ == 0);
  CHECK(text.out_.contains("manifest@1"));
  auto const json = at.cli({"--json", "workflow", "changes"});
  CHECK(json.code_ == 0);
  CHECK(json.out_.contains(R"("format":"centurion.workflow-changes.v1")"));
  CHECK(json.out_.contains(R"("tool":"wf.parallel")"));
  CHECK_FALSE(fs::exists(at.root_ / "centurion.db"));
}

TEST_CASE("workflow check reads folders and exits 1 only when one stops working or cannot be read", "[tool_changes]") {
  auto const at     = bench{};
  auto const folder = at.root_ / "workflows";
  bench::bundle(folder, "old", uses_one);
  bench::bundle(folder, "good", "return 1");
  bench::bundle(folder, "unclear", "return workflow.activity('a', name, '{}')");
  bench::write(at.root_ / "list.json", removal);
  auto const list = (at.root_ / "list.json").string();

  auto const builtin = at.cli({"workflow", "check", folder.string()});
  CHECK(builtin.code_ == 0);
  CHECK(builtin.out_.contains("good@1: fine"));
  CHECK(builtin.out_.contains("installed bundles were not read"));

  auto const found = at.cli({"workflow", "check", folder.string(), "--changes", list});
  CHECK(found.code_ == 1);
  CHECK(found.out_.contains("old@1: must change"));
  CHECK(found.out_.contains("must change before 0.1.0, no longer works: centurion.agent@1 (main.lua:1)"));
  CHECK(found.out_.contains("in its place: centurion.agent@2"));
  CHECK(found.out_.contains("unclear@1: cannot tell"));
  CHECK(found.out_.contains("good@1: fine"));

  // Cannot tell alone stops nothing, and is not fine.
  auto const unclear = at.cli({"--json", "workflow", "check", (folder / "unclear").string(), "--changes", list});
  CHECK(unclear.code_ == 0);
  CHECK(unclear.out_.contains(R"("verdict":"cannot_tell")"));
  CHECK(unclear.out_.contains(R"("installed_read":false)"));
  CHECK(unclear.out_.contains("it does not mean fine"));
  auto const unsaid = at.cli({"workflow", "check", (folder / "unclear").string()});
  CHECK(unsaid.code_ == 0);
  CHECK(unsaid.out_.contains("unclear@1: cannot tell"));
  CHECK(unsaid.out_.contains("does not mean that each is fine"));

  auto const missing = at.cli({"workflow", "check", (at.root_ / "nowhere").string()});
  CHECK(missing.code_ == 1);
  CHECK(missing.err_.contains("cannot be read"));

  CHECK(at.cli({"workflow", "check"}).code_ == 2);
  CHECK(at.cli({"workflow", "check", "--configured", folder.string()}).code_ == 2);
  CHECK(at.cli({"workflow", "check", folder.string(), "--changes", (at.root_ / "none.json").string()}).code_ == 1);
  CHECK_FALSE(fs::exists(at.root_ / "centurion.db"));
}

TEST_CASE("workflow check says what an install or a start of a folder would refuse", "[tool_changes]") {
  auto const at     = bench{};
  auto const folder = at.root_ / "workflows";
  fs::create_directories(at.root_ / "repository" / ".git");
  auto const repository = std::format(R"("repository":"{}")", fs::canonical(at.root_ / "repository").string());
  auto const reads      = std::format(R"({{"capability":"workspace.changes","limits":{{{}}}}})", repository);
  bench::bundle(folder, "good", "return 1", reads);
  // Refused by the install: a module of the folder's own under the library's name.
  bench::write(bench::bundle(folder, "copied", "return 1") / "centurion" / "workflow.lua", "return {}");
  // Refused by the start: a limit that the capability does not take.
  bench::bundle(folder, "limited", "return 1",
                std::format(R"({{"capability":"workspace.changes","limits":{{{},"nonsense":1}}}})", repository));

  // Refused by the install: a blank that the approval question does not show.
  bench::bundle(folder, "blank", "return 1",
                R"({"capability":"workspace.read","limits":{"repository":"/nowhere","max_read_bytes":{"from_input":"given"}}})",
                R"("given":"string")");
  auto const blank = at.cli({"workflow", "check", (folder / "blank").string()});
  INFO(blank.out_ << blank.err_);
  CHECK(blank.code_ == 1);
  CHECK(blank.out_.contains("blank@1: must change"));
  CHECK(blank.out_.contains("is not taken here"));

  auto const good = at.cli({"workflow", "check", (folder / "good").string()});
  INFO(good.out_ << good.err_);
  CHECK(good.code_ == 0);
  CHECK(good.out_.contains("good@1: fine"));

  auto const copied = at.cli({"workflow", "check", (folder / "copied").string()});
  INFO(copied.out_ << copied.err_);
  CHECK(copied.code_ == 1);
  CHECK(copied.out_.contains("copied@1: must change"));
  CHECK(copied.out_.contains("both the workflow's own and a host module"));

  auto const limited = at.cli({"--json", "workflow", "check", (folder / "limited").string()});
  INFO(limited.out_ << limited.err_);
  CHECK(limited.code_ == 1);
  CHECK(limited.out_.contains(R"("verdict":"must_change")"));
  CHECK(limited.out_.contains(R"("tool":"run start")"));
  CHECK(limited.out_.contains("grant_refused"));
  CHECK_FALSE(fs::exists(at.root_ / "centurion.db"));
}

// The check of one bundle that needs @p needs, as `--json` says it.
auto checked_with(bench const& at, std::string_view name, std::string_view needs, std::string_view lua = "return 1") -> outcome {
  auto const folder = bench::bundle(at.root_ / "shaped", name, lua, needs, R"("given":"string","list":"array")");
  return at.cli({"--json", "workflow", "check", folder.string()});
}

TEST_CASE("workflow check judges a grant that holds a blank, and what only the start's check refuses", "[tool_changes]") {
  auto const at   = bench{};
  auto const exec = [](std::string_view more) {
    return std::format(R"({{"capability":"process.exec","limits":{{"worktree":{{"from_input":"given"}},)"
                       R"("programs":[{{"from_input":"given"}},{{"from_input":"given"}}],"env":{{"pass":["PATH"]}},)"
                       R"("max_deadline_ms":{},"max_output_bytes":1048576}}}})",
                       more);
  };
  auto const sound = checked_with(at, "sound", exec("60000"));
  INFO(sound.out_ << sound.err_);
  CHECK(sound.out_.contains(R"("verdict":"fine")"));
  auto const listed =
      checked_with(at, "listed",
                   R"({"capability":"process.exec","limits":{"worktree":{"from_input":"given"},"programs":{"from_input":"list"},)"
                   R"("max_deadline_ms":60000,"max_output_bytes":1048576}})");
  INFO(listed.out_);
  CHECK(listed.out_.contains(R"("verdict":"fine")"));

  auto const unknown = checked_with(at, "unknown-key", exec(R"(60000,"bogus":1)"));
  INFO(unknown.out_);
  CHECK(unknown.code_ == 1);
  CHECK(unknown.out_.contains("unknown key 'bogus'"));
  auto const range = checked_with(at, "range", exec("0"));
  INFO(range.out_);
  CHECK(range.out_.contains(R"("verdict":"must_change")"));

  auto const capability = checked_with(at, "capability", R"({"capability":"x.y","limits":{}})");
  INFO(capability.out_);
  CHECK(capability.code_ == 1);
  CHECK(capability.out_.contains("x.y"));
  CHECK(capability.out_.contains(R"("verdict":"must_change")"));
}

TEST_CASE("workflow check cannot tell of a folder or program that is gone, and says where it was", "[tool_changes]") {
  auto const at = bench{};
  fs::create_directories(at.root_ / "repository" / ".git");
  auto const repository = fs::canonical(at.root_ / "repository").string();
  for (auto const& [name, needs, path] :
       {std::tuple{"folder", std::string{R"({"capability":"workspace.changes","limits":{"repository":"/nowhere/at/all"}})"},
                   std::string_view{"/nowhere/at/all"}},
        std::tuple{"program",
                   std::format(R"({{"capability":"process.exec","limits":{{"worktree":"{}","programs":["/nowhere/bin/tool"],)"
                               R"("max_deadline_ms":60000,"max_output_bytes":1048576}}}})",
                               repository),
                   std::string_view{"/nowhere/bin/tool"}}}) {
    auto const gone = checked_with(at, name, needs);
    INFO(gone.out_ << gone.err_);
    CHECK(gone.code_ == 0);
    CHECK(gone.out_.contains(R"("verdict":"cannot_tell")"));
    CHECK_FALSE(gone.out_.contains("must_change"));
    CHECK(gone.out_.contains(path));
    CHECK(gone.out_.contains("put it back, or name another"));
  }
  // What is wrong beside it is still said.
  auto const both =
      checked_with(at, "both", R"({"capability":"workspace.changes","limits":{"repository":"/nowhere/at/all","bogus":1}})");
  INFO(both.out_);
  CHECK(both.code_ == 1);
  CHECK(both.out_.contains(R"("verdict":"must_change")"));
}

TEST_CASE("workflow check says of a blank it cannot judge that a start decides it, never that it must change", "[tool_changes]") {
  auto const at = bench{};
  fs::create_directories(at.root_ / "repository" / ".git");
  auto const repository = fs::canonical(at.root_ / "repository").string();
  auto const exec       = [&](std::string_view programs) {
    return std::format(R"({{"capability":"process.exec","limits":{{"worktree":"{}","programs":[{}],)"
                       R"("max_deadline_ms":60000,"max_output_bytes":1048576}}}})",
                       repository, programs);
  };
  auto const agent = [&](std::string_view read_dirs) {
    return std::format(R"({{"capability":"agent.run","limits":{{"repository":"{}","vendors":["claude"],)"
                       R"("models":{{"claude":["haiku"]}},"efforts":{{"claude":["low"]}},"tools":["Read"],)"
                       R"("max_budget_usd":0.5,"max_deadline_ms":20000,"read_dirs":[{}]}}}})",
                       repository, read_dirs);
  };
  auto const blank     = std::string{R"({"from_input":"given"})"};
  auto const seven     = blank + "," + blank + "," + blank + "," + blank + "," + blank + "," + blank + "," + blank;
  auto const published = std::format(R"({{"capability":"git.publish","limits":{{"repository":{},)"
                                     R"("remote_url":"https://github.com/me/one.git","github":{{"owner":"me","name":"one"}},)"
                                     R"("base":"main","branch_prefix":"bot/","draft":true,"git":"/bin/ls","gh":"/bin/cat",)"
                                     R"("max_title_bytes":100,"max_body_bytes":1000}}}})",
                                     blank);
  for (auto const& [name, needs, key] :
       {std::tuple{"publish", published, std::string_view{"repository"}},
        std::tuple{"beside", exec(R"("/bin/cat",)" + blank), std::string_view{"programs"}},
        std::tuple{"seven", exec(seven), std::string_view{"programs"}},
        std::tuple{"dirs", agent(blank + "," + blank + "," + blank + "," + blank), std::string_view{"read_dirs"}}}) {
    auto const checked = checked_with(at, name, needs);
    INFO(checked.out_ << checked.err_);
    CHECK(checked.code_ == 0);
    CHECK_FALSE(checked.out_.contains("must_change"));
    if (!checked.out_.contains(R"("verdict":"fine")")) {
      CHECK(checked.out_.contains("not judged: a start decides"));
      CHECK(checked.out_.contains(key));
    }
  }
  // A program that is gone beside another is gone, not listed twice.
  auto const gone = checked_with(at, "gone", exec(R"("/bin/cat","/nowhere/bin/tool")"));
  INFO(gone.out_);
  CHECK(gone.code_ == 0);
  CHECK_FALSE(gone.out_.contains("must_change"));
  CHECK(gone.out_.contains("/nowhere/bin/tool"));
  // A folder that is there and is no work tree is the machine's state too.
  fs::create_directories(at.root_ / "plain");
  auto const plain = checked_with(at, "plain",
                                  std::format(R"({{"capability":"workspace.read","limits":{{"repository":"{}"}}}})",
                                              fs::canonical(at.root_ / "plain").string()));
  INFO(plain.out_);
  CHECK(plain.code_ == 0);
  CHECK(plain.out_.contains(R"("verdict":"cannot_tell")"));
  CHECK(plain.out_.contains("put it back, or name another"));
  // Written twice stays written twice.
  auto const twice = checked_with(at, "twice", exec(R"("/bin/cat","/bin/cat")"));
  INFO(twice.out_);
  CHECK(twice.code_ == 1);
  CHECK(twice.out_.contains("/bin/cat is listed twice"));
}

TEST_CASE("workflow check does not call a child that the manifest does not list fine", "[tool_changes]") {
  auto const at    = bench{};
  auto const named = checked_with(at, "named", "", "return workflow.child('k', 'mine@1', '{}')");
  INFO(named.out_ << named.err_);
  CHECK(named.code_ == 1);
  CHECK(named.out_.contains("child_not_listed"));
}

// What Centurion ships, and the folders of bundles that `CENTURION_SHIPPED_BUNDLES` names, `:` between them: none of them
// has to change. A template whose folder is a placeholder cannot be told of.
TEST_CASE("workflow check reads every shipped bundle as it behaves", "[tool_changes]") {
  auto const at      = bench{};
  auto const root    = fs::path{CENTURION_LUA} / ".." / "plugins" / "centurion" / "skills" / "author-workflow";
  auto       folders = std::vector<fs::path>{root / "examples", root / "library"};
  if (auto const* more = std::getenv("CENTURION_SHIPPED_BUNDLES")) {
    for (auto const part : std::views::split(std::string_view{more}, ':')) {
      folders.emplace_back(std::string_view{part});
    }
  }
  auto bundles = std::vector<fs::path>{};
  for (auto const& folder : folders) {
    REQUIRE(fs::is_directory(folder));
    for (auto const& entry : fs::recursive_directory_iterator{folder}) {
      if (entry.path().filename() == "bundle.json") {
        bundles.push_back(entry.path().parent_path());
      }
    }
  }
  auto untold = std::set<std::string>{};
  for (auto const& each : bundles) {
    auto const checked = at.cli({"--json", "workflow", "check", each.string()});
    INFO(each.string() << '\n' << checked.out_ << checked.err_);
    CHECK(checked.code_ == 0);
    CHECK_FALSE(checked.out_.contains("must_change"));
    if (checked.out_.contains(R"("verdict":"cannot_tell")")) {
      CHECK(checked.out_.contains("put it back, or name another"));
      if (each.string().starts_with(root.string())) {
        untold.insert(each.filename().string());
      }
    }
  }
  CHECK(bundles.size() >= 13);
  CHECK(untold ==
        std::set<std::string>{"agent-answer", "build-then-review", "check", "hold-for-review", "read-and-answer", "review"});
}

TEST_CASE("workflow check --configured reads the folders of config.toml under their prefixed names", "[tool_changes]") {
  auto const at     = bench{};
  auto const folder = at.root_ / "mine";
  bench::bundle(folder, "old", uses_one);
  bench::write(folder / "workflows.json", R"({"schema_version":1,"prefix":"mine"})");
  bench::write(at.home_ / "config.toml", std::format("[workflow_folder.\"mine\"]\npath = \"{}\"\n", folder.string()));
  bench::write(at.root_ / "list.json", removal);
  auto const found = at.cli({"workflow", "check", "--configured", "--changes", (at.root_ / "list.json").string()});
  CHECK(found.code_ == 1);
  CHECK(found.out_.contains("mine/old@1: must change"));

  bench::write(at.home_ / "config.toml", "");
  auto const none = at.cli({"workflow", "check", "--configured"});
  CHECK(none.code_ == 0);
  CHECK(none.out_.contains("no workflow was checked"));

  // A listed folder that is not there is said, and is not a clean answer.
  bench::write(at.home_ / "config.toml",
               std::format("[workflow_folder.\"gone\"]\npath = \"{}\"\n", (at.root_ / "gone").string()));
  auto const gone = at.cli({"workflow", "check", "--configured"});
  CHECK(gone.code_ == 1);
  CHECK(gone.err_.contains("cannot be read"));
}

TEST_CASE("workflow check gives the command that converts an earlier manifest on a line that works as typed",
          "[tool_changes]") {
  auto const at     = bench{};
  auto const folder = at.root_ / "my flows";
  bench::write(folder / "note/bundle.json",
               R"({"schema_version":1,"name":"note","version":1,"entry":"main.lua","lua_version":"5.5",
                   "engine_version":"lua-5.5-v7","input_contract":{"schema_version":1,"additional_properties":false,"required":{}},
                   "authorized_principals":["local"]})");
  bench::write(folder / "note/main.lua", "return 1");
  auto const found   = at.cli({"workflow", "check", (folder / "note").string()});
  auto const command = std::format("Convert it with: centurion workflow convert '{}'\n", (folder / "note").string());
  INFO(found.out_);
  CHECK(found.out_.contains(command));
  CHECK_FALSE(found.out_.contains("\\n"));
  CHECK_FALSE(found.out_.contains("manifest_form"));
}
