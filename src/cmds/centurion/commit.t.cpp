// `centurion.commit@1` through the command tree, as the binary composes it: the fake claude makes the
// run's worktree, a bundle commits steps in it through the activity, and the tests read the repository and the effect log.
// The bundle's `process.exec` grant names the root run's worktree; git is the real git, run with hooks and the file-system
// monitor off.
#include <catch2/catch_test_macros.hpp>

#include <sys/stat.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.process.install;

namespace {

// These tests are about something else, so no start is held for the list of folders and programs.
auto ungated(centurion::engine::runtime::runtime_options options) -> centurion::engine::runtime::runtime_options {
  options.start_check_ = {};
  return options;
}

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace st     = centurion::engine::store;

auto quote(std::string_view text) -> std::string {
  auto result = std::string{"\""};
  for (auto const c : text) {
    if (c == '"' || c == '\\') {
      result += '\\';
      result += c;
    } else if (c == '\n') {
      result += "\\n";
    } else {
      result += c;
    }
  }
  return result + '"';
}

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

auto read(fs::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

// What a command printed, without its trailing newline.
auto capture(std::string const& command, fs::path const& scratch) -> std::string {
  auto const file = scratch / "capture.txt";
  REQUIRE(shell("(" + command + ") > '" + file.string() + "' 2>&1") == 0);
  auto text = read(file);
  while (!text.empty() && text.back() == '\n') {
    text.pop_back();
  }
  return text;
}

// The absolute path of the `git` on PATH.
auto find_git() -> std::string {
  auto const* path = std::getenv("PATH");
  REQUIRE(path != nullptr);
  auto stream = std::istringstream{path};
  auto part   = std::string{};
  while (std::getline(stream, part, ':')) {
    auto const candidate = fs::path{part} / "git";
    if (!part.empty() && fs::exists(candidate)) {
      return candidate.string();
    }
  }
  FAIL("no git on PATH");
  return {};
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto parse(std::string const& text) -> json::document {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto string_at(json::document const& document, std::string_view pointer) -> std::string {
  CAPTURE(pointer);
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto bool_at(json::document const& document, std::string_view pointer) -> bool {
  CAPTURE(pointer);
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<bool>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto count_of(std::string const& haystack, std::string_view needle) -> std::size_t {
  auto count = std::size_t{};
  for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

/// A repository, the fake claude and the composition the binary builds, with the bundle that commits steps.
class commit_space {
  fs::path                                     _root;
  std::string                                  _git;
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  commit_space() : _git(find_git()) {
    auto pattern = (fs::temp_directory_path() / "centurion-commit-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    fs::create_directories(repository());
    write(repository() / "NOTES.md", "The colour of the sky in this repo is teal.\n");
    write(repository() / ".gitignore", "build.log\n");
    REQUIRE(shell("git init -q -b main '" + repository().string() + "' && git -C '" + repository().string() +
                  "' add -A && git -C '" + repository().string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    REQUIRE(centurion::host::add_agent_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_workspace_activity(*_registry).has_value());
    auto const agent = settings();
    _options         = ungated(centurion::host::runtime_options(_root / "centurion.db", _registry, agent));
    auto installed =
        centurion::process::install(*_registry, _options, {.worktree_for_root_run_ = centurion::host::worktree_resolver(agent)});
    REQUIRE(installed.has_value());
    install_bundle();
  }
  commit_space(commit_space const&)                    = delete;
  auto operator=(commit_space const&) -> commit_space& = delete;
  ~commit_space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto root() const -> fs::path {
    return _root;
  }
  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  [[nodiscard]] auto worktrees() const -> fs::path {
    return _root / "state/worktrees";
  }
  [[nodiscard]] auto settings() const -> centurion::capabilities::agent_run::options {
    auto out    = centurion::capabilities::agent_run::options{};
    out.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    out.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    out.worktrees_root_ = worktrees();
    out.evidence_root_  = _root / "state/evidence";
    return out;
  }

  /// A git command in the shared repository, printed.
  [[nodiscard]] auto git(std::string const& words) const -> std::string {
    return capture("git -C '" + repository().string() + "' " + words, _root);
  }

  /// The bundle: its input's `steps` are interpreted one by one, each under its own workflow key, and the results come back
  /// in order. `agent` makes the worktree and edits it, `sh` runs a script as a check does, `commit` calls the activity.
  void install_bundle() const {
    auto const bundle = _root / "bundle";
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":["commit-child@1"],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"commit-steps","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
            R"("required":{{"mode":"string"}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"agent.run","limits":{{"repository":{},"vendors":["claude"],"models":["haiku"],)"
            R"("efforts":["low"],"tools":["Read","Grep","Glob"],"max_budget_usd":0.5,"max_deadline_ms":120000}}}},)"
            R"({{"capability":"process.exec","limits":{{"worktree":{{"root_run":true,"repository":{}}},)"
            R"("programs":[{},"/bin/sh"],"env":{{"pass":["PATH"]}},"max_deadline_ms":60000,)"
            R"("max_output_bytes":65536}}}},)"
            R"({{"capability":"workspace.changes","limits":{{"repository":{}}}}}]}})",
            quote(repository().string()), quote(repository().string()), quote(_git), quote(repository().string())));
    write(bundle / "main.lua", R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())
local results = {}
for index, step in ipairs(input.steps) do
  local key = "step-" .. index
  if step.op == "agent" then
    wf.agent("edit-files", { max_budget_usd = 0.5, deadline_ms = 60000 })
    results[index] = "agent"
  elseif step.op == "changes" then
    local snapshot = wf.changes("gate")
    local paths = {}
    for _, file in ipairs(snapshot.files) do
      paths[#paths + 1] = file.status .. " " .. file.path
    end
    results[index] = { files = table.concat(paths, "\n") }
  elseif step.op == "sh" then
    results[index] = json.decode(workflow.activity(key, "centurion.check@1",
      json.encode({ name = key, argv = { "/bin/sh", "-c", step.script } })))
  elseif step.op == "ask" then
    workflow.interact(key, json.encode({ version = 1, type = "question", prompt = "Go on?" }))
    results[index] = "asked"
  elseif step.op == "child" then
    results[index] = json.decode(workflow.child(key, "commit-child", json.encode(step.request)))
  else
    results[index] = json.decode(workflow.activity(key, "centurion.commit@1", json.encode(step.request)))
  end
end
return workflow.complete(json.encode({ results = results }))
)lua");
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
    install_child_bundle();
  }

  /// The child of a `child` step: it commits its input, under a grant for the root run's worktree.
  void install_child_bundle() const {
    auto const bundle = _root / "child";
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"commit-child","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
            R"("required":{{}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"process.exec","limits":{{"worktree":{{"root_run":true,"repository":{}}},)"
            R"("programs":[{}],"env":{{"pass":["PATH"]}},"max_deadline_ms":60000,"max_output_bytes":65536}}}}]}})",
            quote(repository().string()), quote(_git)));
    write(bundle / "main.lua",
          "return workflow.complete(workflow.activity(\"commit\", \"centurion.commit@1\", workflow.input()))\n");
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  /// Runs the run on with a runtime opened from the application's base options, as `serve` does, until it ends.
  [[nodiscard]] auto serve_until_ended(std::string const& run) const -> outcome {
    {
      auto host = engine::runtime::runtime::open(_options);
      REQUIRE(host.has_value());
      REQUIRE(host->recover().has_value());
      REQUIRE(host->start().has_value());
      // The command line needs a registry of its own while this one is open, so the run is read from the runtime.
      for (auto tries = 0; tries < 300; ++tries) {
        auto const read = host->workflows().run(run);
        REQUIRE(read.has_value());
        REQUIRE(read->has_value());
        if (auto const status = (**read).status_; status == st::run_status::completed || status == st::run_status::failed) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
      }
      static_cast<void>(host->stop());
    }
    return cli({"--json", "run", "show", run});
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", (_root / "centurion.db").string()});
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

  /// Starts the bundle with @p steps (a JSON array) and waits for it.
  [[nodiscard]] auto start(std::string const& steps, std::string const& key) const -> outcome {
    return cli({"--json", "run", "start", "commit-steps", "--input", R"({"mode":"x","steps":)" + steps + "}", "--wait",
                "--timeout", "60", "--local", "--key", key});
  }

  /// The run's recorded capability calls, as `run effects --json` prints them.
  [[nodiscard]] auto effects(std::string const& run) const -> std::string {
    auto const shown = cli({"--json", "run", "effects", run});
    INFO(shown.out_ << shown.err_);
    REQUIRE(shown.code_ == 0);
    return shown.out_;
  }
};

auto agent_step() -> std::string {
  return R"({"op":"agent"})";
}

auto commit_step(std::string_view step_key, std::string_view message, std::string_view branch = "", std::string_view base = "")
    -> std::string {
  auto request = std::format(R"({{"step_key":{},"message":{})", quote(step_key), quote(message));
  if (!branch.empty()) {
    request += std::format(R"(,"branch":{})", quote(branch));
  }
  if (!base.empty()) {
    request += std::format(R"(,"base":{})", quote(base));
  }
  return R"({"op":"commit","request":)" + request + "}}";
}

auto ask_step() -> std::string {
  return R"({"op":"ask"})";
}

// The request of @p commit, a `commit_step`, made by a child run.
auto in_child(std::string commit) -> std::string {
  return commit.replace(commit.find(R"("commit")"), std::string_view{R"("commit")"}.size(), R"("child")");
}

auto changes_step() -> std::string {
  return R"({"op":"changes"})";
}

auto sh_step(std::string_view script) -> std::string {
  return std::format(R"({{"op":"sh","script":{}}})", quote(script));
}

auto steps_of(std::initializer_list<std::string> steps) -> std::string {
  auto text = std::string{"["};
  for (auto const& step : steps) {
    text += (text.size() > 1 ? "," : "") + step;
  }
  return text + "]";
}

} // namespace

TEST_CASE("the first commit creates the branch and carries the step trailer and Centurion's identity", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  auto const ran   = space.start(
      steps_of({agent_step(), commit_step("run-1/step-one", "feat: add the file\n\nWhy it matters.\n", "feat/one")}), "one");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(string_at(result, "/status") == "completed");
  auto const commit = string_at(result, "/result/results/1/commit");
  CHECK(bool_at(result, "/result/results/1/created"));
  CHECK(string_at(result, "/result/results/1/branch") == "feat/one");
  CHECK(string_at(result, "/result/results/1/step_key") == "run-1/step-one");

  // The branch is in the shared repository, one commit past the base, holding what the agent wrote.
  CHECK(space.git("rev-parse refs/heads/feat/one") == commit);
  CHECK(space.git("rev-list --count refs/heads/feat/one") == "2");
  CHECK(space.git("show refs/heads/feat/one:NEW.txt") == "a new file");
  CHECK(space.git("show refs/heads/feat/one:NOTES.md").contains("teal"));
  auto const message = space.git("log -1 --format=%B refs/heads/feat/one");
  CHECK(message.starts_with("feat: add the file\n\nWhy it matters.\n"));
  CHECK(message.contains("Centurion-Step: run-1/step-one"));
  CHECK_FALSE(message.contains("Signed-off-by"));
  CHECK(space.git("log -1 --format='%an <%ae> %cn <%ce>' refs/heads/feat/one") ==
        "Centurion <centurion@centurion.invalid> Centurion <centurion@centurion.invalid>");
  // The ignored file the agent wrote stays out of the commit.
  CHECK(space.git("ls-tree --name-only -r refs/heads/feat/one").find("build.log") == std::string::npos);
  // The main branch did not move.
  CHECK(space.git("rev-list --count main") == "1");
#endif
}

TEST_CASE("a child run commits in the root run's worktree when a runtime opened as serve opens it continues the run",
          "[commit][serve]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space  = commit_space{};
  auto const parked = space.start(
      steps_of({agent_step(), ask_step(), in_child(commit_step("run-1/step-one", "feat: add the file\n", "feat/child"))}),
      "child");
  INFO(parked.out_ << parked.err_);
  auto const waiting = parse(parked.out_);
  REQUIRE(string_at(waiting, "/status") == "waiting_user");
  auto const run    = string_at(waiting, "/id");
  auto const listed = space.cli({"--json", "interaction", "list"});
  INFO(listed.out_ << listed.err_);
  auto const at = listed.out_.find(R"("id":")");
  REQUIRE(at != std::string::npos);
  auto const id       = listed.out_.substr(at + 6, listed.out_.find('"', at + 6) - at - 6);
  auto const answered = space.cli({"interaction", "answer", id, "yes", "--key", "a-1"});
  INFO(answered.out_ << answered.err_);
  REQUIRE(answered.code_ == 0);

  auto const shown = space.serve_until_ended(run);
  INFO(shown.out_ << shown.err_);
  auto const done = parse(shown.out_);
  REQUIRE(string_at(done, "/status") == "completed");
  CHECK(string_at(done, "/result/results/2/branch") == "feat/child");
  CHECK(space.git("rev-parse refs/heads/feat/child") == string_at(done, "/result/results/2/commit"));
  CHECK(space.git("show refs/heads/feat/child:NEW.txt") == "a new file");
#endif
}

TEST_CASE("a replayed step returns the same commit and makes no second one", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  // The same step key under two workflow keys: the second call finds the trailer before it stages anything, even though
  // the worktree changed in between.
  auto const ran =
      space.start(steps_of({agent_step(), commit_step("run-1/step-one", "feat: one", "feat/one"),
                            sh_step("echo changed >> NEW.txt"), commit_step("run-1/step-one", "feat: one, again", "feat/one")}),
                  "replay");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  auto const first  = string_at(result, "/result/results/1/commit");
  CHECK(string_at(result, "/result/results/3/commit") == first);
  CHECK(bool_at(result, "/result/results/3/created"));
  CHECK(string_at(result, "/result/results/3/branch") == "feat/one");
  CHECK(space.git("rev-list --count refs/heads/feat/one") == "2");
  // Nothing was staged by the second call: the edit is still only in the worktree.
  CHECK(space.git("show refs/heads/feat/one:NEW.txt") == "a new file");
#endif
}

TEST_CASE("the branch switch counts as done when HEAD is already that branch", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  auto const ran   = space.start(steps_of({agent_step(), commit_step("run-1/one", "feat: one", "feat/two"),
                                           sh_step("echo more >> NEW.txt"), commit_step("run-1/two", "feat: two", "feat/two")}),
                                 "twice");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  auto const first  = string_at(result, "/result/results/1/commit");
  auto const second = string_at(result, "/result/results/3/commit");
  CHECK(first != second);
  CHECK(bool_at(result, "/result/results/3/created"));
  CHECK(string_at(result, "/result/results/3/branch") == "feat/two");
  CHECK(space.git("rev-list --count refs/heads/feat/two") == "3");
  CHECK(space.git("rev-parse refs/heads/feat/two~1") == first);
  CHECK(space.git("show refs/heads/feat/two:NEW.txt") == "a new file\nmore");
  // The branch was switched to once.
  auto const effects = space.effects(string_at(result, "/id"));
  CHECK(count_of(effects, R"("switch")") == 1);
  CHECK(count_of(effects, R"("commit")") == 2);
#endif
}

TEST_CASE("a commit without a branch stays on the current one, and a clean tree makes no commit", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  auto const ran   = space.start(steps_of({agent_step(), commit_step("run-1/one", "feat: one", "feat/clean"),
                                           commit_step("run-1/two", "feat: nothing to do"), sh_step("echo more >> NEW.txt"),
                                           commit_step("run-1/three", "feat: three")}),
                                 "clean");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  auto const first  = string_at(result, "/result/results/1/commit");
  CHECK_FALSE(bool_at(result, "/result/results/2/created"));
  CHECK(string_at(result, "/result/results/2/commit") == first);
  CHECK(string_at(result, "/result/results/2/branch") == "feat/clean");
  CHECK(bool_at(result, "/result/results/4/created"));
  CHECK(string_at(result, "/result/results/4/commit") != first);
  CHECK(space.git("rev-list --count refs/heads/feat/clean") == "3");
#endif
}

TEST_CASE("a repository's hook and its file-system monitor do not run", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space       = commit_space{};
  auto const hook        = space.repository() / ".git/hooks/pre-commit";
  auto const watch       = space.root() / "fsmonitor.sh";
  auto const ran_hook    = space.root() / "hook-ran";
  auto const ran_monitor = space.root() / "monitor-ran";
  write(hook, "#!/bin/sh\ntouch '" + ran_hook.string() + "'\nexit 1\n");
  write(watch, "#!/bin/sh\ntouch '" + ran_monitor.string() + "'\nexit 1\n");
  REQUIRE(::chmod(hook.c_str(), 0755) == 0);
  REQUIRE(::chmod(watch.c_str(), 0755) == 0);
  REQUIRE(shell("git -C '" + space.repository().string() + "' config core.fsmonitor '" + watch.string() + "'") == 0);

  // Controls: the same repository runs both when git is called plainly.
  static_cast<void>(shell("git -C '" + space.repository().string() + "' status > /dev/null 2>&1"));
  CHECK(fs::exists(ran_monitor));
  static_cast<void>(shell("git -C '" + space.repository().string() + "' hook run pre-commit > /dev/null 2>&1"));
  CHECK(fs::exists(ran_hook));
  fs::remove(ran_monitor);
  fs::remove(ran_hook);

  auto const ran = space.start(steps_of({agent_step(), commit_step("run-1/one", "feat: one", "feat/hooks")}), "hooks");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  CHECK(bool_at(parse(ran.out_), "/result/results/1/created"));
  CHECK_FALSE(fs::exists(ran_hook));
  CHECK_FALSE(fs::exists(ran_monitor));
  CHECK(space.git("rev-list --count refs/heads/feat/hooks") == "2");
#endif
}

TEST_CASE("no call fetches, pushes or names a remote, and none signs off", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  auto const ran   = space.start(steps_of({agent_step(), commit_step("run-1/one", "feat: one", "feat/calls"),
                                           sh_step("echo more >> NEW.txt"), commit_step("run-1/two", "feat: two")}),
                                 "calls");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const effects = space.effects(string_at(parse(ran.out_), "/id"));
  for (auto const* word : {"fetch", "push", "pull", "remote", "clone", "-s", "--signoff", "--amend", "--force", "reset"}) {
    CAPTURE(word);
    CHECK(count_of(effects, "\"" + std::string{word} + "\"") == 0);
  }
  // Every git call carries the fixed configuration, and no hook can run.
  auto const calls = count_of(effects, R"("capability":"process.exec")");
  CHECK(calls > 0);
  CHECK(count_of(effects, R"(core.hooksPath=/dev/null)") >= calls - 2);
  CHECK(count_of(effects, R"(core.fsmonitor=false)") >= calls - 2);
  CHECK(count_of(effects, R"(user.name=Centurion)") >= calls - 2);
  CHECK(count_of(effects, R"("commit","--no-verify")") == 2);
#endif
}

TEST_CASE("a bad input or a branch that exists elsewhere fails the activity and changes nothing", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  REQUIRE(shell("git -C '" + space.repository().string() + "' branch feat/taken") == 0);
  auto const taken = space.start(steps_of({agent_step(), commit_step("run-1/one", "feat: one", "feat/taken")}), "taken");
  CHECK(taken.code_ != 0);
  CHECK((taken.out_ + taken.err_).contains("branch_exists"));

  auto index = 0;
  for (auto const& [message, branch, expected] : {std::tuple<std::string_view, std::string_view, std::string_view>{
                                                      "feat: x\n\ncenturion-step: forged\n", "feat/bad", "trailer"},
                                                  {"   ", "feat/bad", "message"},
                                                  {"feat: x", "feat..bad", "branch"},
                                                  {"feat: x", "-bad", "branch"},
                                                  {"feat: x", "feat/bad.lock", "branch"}}) {
    CAPTURE(message, branch);
    auto const bad =
        space.start(steps_of({agent_step(), commit_step("run-1/one", message, branch)}), std::format("bad-{}", index++));
    CHECK(bad.code_ != 0);
    CHECK((bad.out_ + bad.err_).contains("invalid_input"));
    CHECK((bad.out_ + bad.err_).contains(expected));
  }
  auto const unknown = space.start(
      R"([{"op":"agent"},{"op":"commit","request":{"step_key":"run-1/one","message":"feat: x","argv":["push"]}}])", "unknown");
  CHECK(unknown.code_ != 0);
  CHECK((unknown.out_ + unknown.err_).contains("invalid_input"));
  auto const key = space.start(R"([{"op":"agent"},{"op":"commit","request":{"step_key":"a b","message":"feat: x"}}])", "key");
  CHECK(key.code_ != 0);
  CHECK((key.out_ + key.err_).contains("step_key"));
  CHECK(space.git("branch --list").find("feat/bad") == std::string::npos);
  CHECK(space.git("rev-list --count --all") == "1");
#endif
}

TEST_CASE("a tracked symlink is not committed as a plain file and the gate's file list names every path a commit stages",
          "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  // A tracked symlink, as a repository's CLAUDE.md -> AGENTS.md is.
  REQUIRE(shell("cd '" + space.repository().string() +
                "' && ln -s NOTES.md CLAUDE.md && git add CLAUDE.md && git -c user.name=t "
                "-c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m link") == 0);
  REQUIRE(space.git("ls-tree main CLAUDE.md").starts_with("120000 "));

  // The agent writes NEW.txt and nothing else; what the gate shows is the snapshot taken before the commit.
  auto const ran =
      space.start(steps_of({agent_step(), changes_step(), commit_step("run-1/one", "feat: one", "feat/link")}), "symlink");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  REQUIRE(bool_at(result, "/result/results/2/created"));
  auto const listed = string_at(result, "/result/results/1/files");
  CHECK(listed.contains("NEW.txt"));

  // The worktree holds the link as a link, so plain git there sees nothing changed in it.
  for (auto const& entry : fs::directory_iterator{space.worktrees()}) {
    // A run's `HOME` is beside its worktree and is no work tree.
    if (entry.is_directory() && entry.path().extension() != ".home") {
      CHECK(fs::is_symlink(fs::symlink_status(entry.path() / "CLAUDE.md")));
      CHECK(capture("git -C '" + entry.path().string() + "' status --porcelain", space.root()).find("CLAUDE.md") ==
            std::string::npos);
    }
  }

  // The commit changes the paths the gate listed, and no others: the symlink is still a symlink, with no type change.
  auto const staged = space.git("diff --name-status --no-renames main refs/heads/feat/link");
  CHECK(staged.find("T\tCLAUDE.md") == std::string::npos);
  CHECK(staged.find("CLAUDE.md") == std::string::npos);
  CHECK(space.git("ls-tree refs/heads/feat/link CLAUDE.md").starts_with("120000 "));
  for (auto at = std::size_t{}; at < staged.size();) {
    auto const end  = std::min(staged.find('\n', at), staged.size());
    auto const line = staged.substr(at, end - at);
    auto const tab  = line.find('\t');
    REQUIRE(tab != std::string::npos);
    CAPTURE(line, listed);
    CHECK(listed.contains(line.substr(tab + 1)));
    at = end + 1;
  }
#endif
}

TEST_CASE("a commit refuses a type change and more paths than a gate lists, and stages nothing", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  REQUIRE(shell("cd '" + space.repository().string() +
                "' && ln -s NOTES.md CLAUDE.md && git add CLAUDE.md && git -c user.name=t "
                "-c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m link") == 0);

  // The agent writes a file over the tracked link: git sees a type change, and the gate could not tell it from an edit.
  auto const typed = space.start(steps_of({agent_step(), sh_step("rm CLAUDE.md && printf 'long content\\n' > CLAUDE.md"),
                                           commit_step("run-1/typed", "feat: typed", "feat/typed")}),
                                 "typed");
  CHECK(typed.code_ != 0);
  CHECK((typed.out_ + typed.err_).contains("type_change"));
  CHECK(space.git("rev-list --count refs/heads/feat/typed") == "2");
  for (auto const& entry : fs::directory_iterator{space.worktrees()}) {
    // A run's `HOME` is beside its worktree and is no work tree.
    if (entry.is_directory() && entry.path().extension() != ".home") {
      // Nothing is left staged.
      CHECK(capture("git -C '" + entry.path().string() + "' diff --cached --name-only", space.root()).empty());
    }
  }
  CHECK(space.git("ls-tree main CLAUDE.md").starts_with("120000 "));

  // 65 new paths are more than a gate lists (64).
  auto const many = space.start(steps_of({agent_step(), sh_step("i=0; while [ $i -lt 65 ]; do : > f$i.txt; i=$((i+1)); done"),
                                          commit_step("run-1/many", "feat: many", "feat/many")}),
                                "many");
  CHECK(many.code_ != 0);
  CHECK((many.out_ + many.err_).contains("too_many_paths"));
  CHECK(space.git("rev-list --count refs/heads/feat/many") == "2");
#endif
}

TEST_CASE("a commit stages exactly 64 paths of 100 bytes, and refuses a longer path", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  // The most a gate lists: 64 paths, the longest of 100 bytes.
  auto const fits = space.start(steps_of({agent_step(),
                                          sh_step("i=1; while [ $i -le 61 ]; do : > f$i.txt; i=$((i+1)); done; "
                                                  "n=$(printf 'x%.0s' $(seq 1 96)); : > $n.txt"),
                                          commit_step("run-1/fits", "feat: fits", "feat/fits")}),
                                "fits");
  INFO(fits.out_ << fits.err_);
  REQUIRE(fits.code_ == 0);
  // The agent's own two files (NOTES.md, NEW.txt), 61 more and the one of 100 bytes.
  auto const names = space.git("diff --name-only main refs/heads/feat/fits");
  CHECK(std::ranges::count(names, '\n') == 63);

  // A path of 101 bytes is cut in the gate's list, so the commit would stage a path the gate cannot name.
  auto const longer = space.start(steps_of({agent_step(), sh_step("n=$(printf 'y%.0s' $(seq 1 97)); : > $n.txt"),
                                            commit_step("run-1/long", "feat: long", "feat/long")}),
                                  "long");
  CHECK(longer.code_ != 0);
  CHECK((longer.out_ + longer.err_).contains("path_not_listable"));
  CHECK(space.git("rev-list --count refs/heads/feat/long") == "1");
#endif
}

TEST_CASE("a commit counts the paths since the base, so several commits cannot pass what the last gate lists", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  auto const base  = space.git("rev-parse main");
  // 40 paths since the base: committed. 30 more are 70 since the base, more than a gate lists, though the commit holds only 30.
  auto const ran = space.start(steps_of({agent_step(), sh_step("i=1; while [ $i -le 40 ]; do : > a$i.txt; i=$((i+1)); done"),
                                         commit_step("run-1/first", "feat: first", "feat/sum", base),
                                         sh_step("i=1; while [ $i -le 30 ]; do : > b$i.txt; i=$((i+1)); done"),
                                         commit_step("run-1/second", "feat: second", "feat/sum", base)}),
                               "sum");
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("too_many_paths"));
  CHECK(space.git("rev-list --count refs/heads/feat/sum") == "2");
  for (auto const& entry : fs::directory_iterator{space.worktrees()}) {
    // A run's `HOME` is beside its worktree and is no work tree.
    if (entry.is_directory() && entry.path().extension() != ".home") {
      CHECK(capture("git -C '" + entry.path().string() + "' diff --cached --name-only", space.root()).empty());
    }
  }
#endif
}

TEST_CASE("a commit refuses to drop a path an earlier commit since the base added or changed, and stages nothing", "[commit]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = commit_space{};
  auto const base  = space.git("rev-parse main");
  // The first commit adds secret.txt; the second removes it. The net diff since the base would not name secret.txt, though the
  // branch holds it in history, so no gate and no pull request text would show it: the second commit is refused.
  auto const added = space.start(
      steps_of({agent_step(), sh_step(": > secret.txt"), commit_step("run-1/first", "feat: first", "feat/drop", base),
                sh_step("rm secret.txt; : > keep.txt"), commit_step("run-1/second", "feat: second", "feat/drop", base)}),
      "drop");
  CHECK(added.code_ != 0);
  CHECK((added.out_ + added.err_).contains("path_dropped"));
  CHECK(space.git("rev-list --count refs/heads/feat/drop") == "2");
  CHECK(space.git("ls-tree -r --name-only refs/heads/feat/drop").contains("secret.txt"));
  CHECK_FALSE(space.git("ls-tree -r --name-only refs/heads/feat/drop").contains("keep.txt"));

  // A path the first commit changed and the second returns to its base content is no different since the base: also refused.
  auto const reverted = space.start(
      steps_of({agent_step(), sh_step("echo extra >> .gitignore"), commit_step("run-2/first", "feat: first", "feat/revert", base),
                sh_step("printf 'build.log\\n' > .gitignore"), commit_step("run-2/second", "feat: second", "feat/revert", base)}),
      "revert");
  CHECK(reverted.code_ != 0);
  CHECK((reverted.out_ + reverted.err_).contains("path_dropped"));
  CHECK(space.git("rev-list --count refs/heads/feat/revert") == "2");
  for (auto const& entry : fs::directory_iterator{space.worktrees()}) {
    // A run's `HOME` is beside its worktree and is no work tree.
    if (entry.is_directory() && entry.path().extension() != ".home") {
      CHECK(capture("git -C '" + entry.path().string() + "' diff --cached --name-only", space.root()).empty());
    }
  }

  // The same commits without a deletion are fine: every path stays in the net diff.
  auto const kept = space.start(
      steps_of({agent_step(), sh_step(": > a.txt"), commit_step("run-3/first", "feat: first", "feat/kept", base),
                sh_step("echo more >> a.txt; : > b.txt"), commit_step("run-3/second", "feat: second", "feat/kept", base)}),
      "kept");
  INFO(kept.out_ << kept.err_);
  CHECK(kept.code_ == 0);
  CHECK(space.git("rev-list --count refs/heads/feat/kept") == "3");
#endif
}
