// Pools of slots end to end: runs whose steps state what they use and command lines under `pool run`, served by the built
// `centuriond` in a temporary home.
#include <catch2/catch_test_macros.hpp>

#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

import centurion.host.grant_list;
import std;
import centurion.cmd.centurion.application;
import centurion.daemon;
import centurion.engine.transport;
import centurion.engine.runtime;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
using namespace std::chrono_literals;

class variable {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  variable(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    value ? ::setenv(_name.c_str(), value->c_str(), 1) : ::unsetenv(_name.c_str());
  }
  variable(variable const&)                    = delete;
  auto operator=(variable const&) -> variable& = delete;
  ~variable() {
    _previous ? ::setenv(_name.c_str(), _previous->c_str(), 1) : ::unsetenv(_name.c_str());
  }
};

auto slurp(fs::path const& path) -> std::string {
  auto file = std::ifstream{path};
  return {std::istreambuf_iterator<char>{file}, {}};
}

auto spill(fs::path const& path, std::string_view text) -> void {
  auto file = std::ofstream{path};
  file << text;
  REQUIRE(file.good());
}

auto eventually(std::function<bool()> const& done, std::chrono::milliseconds within = 60s) -> bool {
  auto const until = std::chrono::steady_clock::now() + within;
  while (!done()) {
    if (std::chrono::steady_clock::now() > until) {
      return false;
    }
    std::this_thread::sleep_for(20ms);
  }
  return true;
}

// Waits for a child this test started; its status as a shell gives it, or -1 when it does not end.
auto finish(::pid_t child) -> int {
  auto status = 0;
  if (!eventually([&] { return ::waitpid(child, &status, WNOHANG) == child; })) {
    ::kill(child, SIGKILL);
    ::waitpid(child, &status, 0);
    return -1;
  }
  return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}

struct spawned {
  ::pid_t  child_{};
  fs::path out_;
  fs::path err_;
};

// A temporary `CENTURION_HOME` with its database, short enough for the daemon's socket, and a directory that runs' steps
// work in. A step writes `<tag> start` and `<tag> end` to `log` there, and between them waits for the file `<tag>.go`, or
// runs what the test gives it.
class home {
  fs::path                  _root;
  std::unique_ptr<variable> _home;
  variable                  _daemon{"CENTURIOND", std::string{CENTURIOND_BIN}};
  variable                  _database{"CENTURION_DATABASE", std::nullopt};
  variable                  _store{"CENTURION_STORE", std::nullopt};
  variable                  _lease{"CENTURION_POOL_LEASE", std::nullopt};
  variable                  _step{"CENTURION_POOL_DATABASE", std::nullopt};
  mutable int               _spawned{};

public:
  explicit home(int heavy = 0) {
    auto pattern = std::string{"/tmp/cpl-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    _home = std::make_unique<variable>("CENTURION_HOME", (_root / "h").string());
    fs::create_directories(_root / "h" / "data");
    fs::create_directories(_root / "work");
    configure(heavy != 0 ? std::format("[pools]\nheavy = {}\n", heavy) : std::string{});
    spill(work() / "step.sh", "echo \"$1 start\" >> log\nshift_tag=$1; shift\n\"$@\"\nstatus=$?\necho \"$shift_tag end\" >> log\n"
                              "exit $status\n");
    spill(work() / "hold.sh", "while [ ! -e \"$1\" ]; do sleep 0.05; done\n");
  }
  home(home const&)                    = delete;
  auto operator=(home const&) -> home& = delete;
  ~home() {
    // Every held step ends before the daemon that runs it is stopped.
    for (auto const* tag : {"a", "b", "c"}) {
      release(tag);
    }
    if (auto const pid = daemon(); pid > 0) {
      ::kill(pid, SIGTERM); // a daemon this case's commands started
      static_cast<void>(eventually([&] { return !engine::transport::served_by(database()); }, 40s));
    }
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "h" / "data" / "centurion.db";
  }
  [[nodiscard]] auto work() const -> fs::path {
    return _root / "work";
  }
  [[nodiscard]] auto daemon() const -> ::pid_t {
    return engine::transport::served_by(database()).value_or(0);
  }
  [[nodiscard]] auto log() const -> std::string {
    return slurp(work() / "log");
  }
  [[nodiscard]] auto logged(std::string_view line) const -> bool {
    return eventually([&] { return log().contains(line); });
  }
  auto release(std::string_view tag) const -> void {
    spill(work() / std::format("{}.go", tag), "");
  }

  // Runs `centurion WORDS...` in this process.
  [[nodiscard]] auto cli(std::vector<std::string> words) const -> std::pair<int, std::string> {
    auto composed = centurion::daemon::compose(database());
    REQUIRE(composed.has_value());
    auto application = app::make_application(composed->options_);
    REQUIRE(application.has_value());
    words.insert(words.begin(), "centurion");
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto       out  = std::ostringstream{};
    auto       err  = std::ostringstream{};
    auto const code = application->run(pointers, out, err);
    return {code, out.str() + err.str()};
  }

  // Starts the built `centurion WORDS...` as a process of its own.
  [[nodiscard]] auto spawn(std::vector<std::string> words) const -> spawned {
    auto const number = ++_spawned;
    auto       made   = spawned{.out_ = _root / std::format("{}.out", number), .err_ = _root / std::format("{}.err", number)};
    words.insert(words.begin(), CENTURION_BIN);
    auto argv = std::vector<char*>{};
    for (auto& word : words) {
      argv.push_back(word.data());
    }
    argv.push_back(nullptr);
    auto actions = ::posix_spawn_file_actions_t{};
    REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
    REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0);
    REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, made.out_.c_str(), O_WRONLY | O_CREAT, 0600) == 0);
    REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, made.err_.c_str(), O_WRONLY | O_CREAT, 0600) == 0);
    auto const spawned_status = ::posix_spawn(&made.child_, CENTURION_BIN, &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    REQUIRE(spawned_status == 0);
    return made;
  }

  // Installs a bundle of its own name and script, with no grant unless @p grants names them.
  [[nodiscard]] auto install_script(std::string const& name, std::string_view script, std::string_view grants = "") const
      -> std::pair<int, std::string> {
    auto const bundle = _root / name;
    fs::create_directories(bundle);
    spill(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"name":"{}","version":1,"entry":"main.lua",
"lua_version":"5.5","engine_version":"lua-5.5-v12","pools":{{"heavy":1}},
"input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},
"authorized_principals":["local"],"needs":[{}]}})",
            name, grants));
    spill(bundle / "main.lua", script);
    if (!grants.empty()) {
      list_work(bundle, name);
    }
    return cli({"bundle", "install", bundle.string()});
  }

  // Installs the bundle whose one step runs `step.sh` with the input's `tag` and `argv`, heavy when the input says so.
  auto install() const -> void {
    auto const bundle = _root / "bundle";
    write_step_bundle(bundle);
    list_work(bundle, "pooled");
    auto const [code, text] = cli({"bundle", "install", bundle.string()});
    INFO(text);
    REQUIRE(code == 0);
  }

  // Puts that bundle in a workflow folder of `config.toml` with the prefix `acme`, for a start to install.
  auto offer_in_folder() const -> void {
    auto const folder = _root / "folder";
    write_step_bundle(folder / "pooled");
    spill(folder / "workflows.json", R"({"schema_version":1,"prefix":"acme"})");
    configure(std::format("[workflow_folder.\"acme\"]\npath = \"{}\"\n", folder.string()));
    list_work(folder / "pooled", "acme/pooled");
  }

  // The steps of these runs work in `work` and start the shell, which are listed so that no start waits for a person.
  auto configure(std::string_view settings) const -> void {
    spill(_root / "h" / "config.toml", std::string{settings});
  }

  // Lists the work folder and the shell for the workflow of a bundle's directory, installed as `name`, as a yes would.
  auto list_work(fs::path const& bundle, std::string_view name) const -> void {
    namespace grants = centurion::host::grant_list;
    auto const read  = engine::runtime::read_bundle(bundle);
    REQUIRE(read.has_value());
    auto const needed = std::vector{grants::allowed_item(grants::kind::folder, work().string()).value(),
                                    grants::allowed_item(grants::kind::program, "/bin/sh").value()};
    auto const who    = grants::workflow_of(name, read->version_, read->content_sha256_, {});
    REQUIRE(grants::add(_root / "h" / "config.toml", who, needed, std::chrono::seconds{20}).has_value());
  }

  auto write_step_bundle(fs::path const& bundle) const -> void {
    fs::create_directories(bundle);
    spill(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"name":"pooled","version":1,"entry":"main.lua",
"lua_version":"5.5","engine_version":"lua-5.5-v12","pools":{{"heavy":1}},
"input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},
"authorized_principals":["local"],
"needs":[{{"capability":"process.exec","limits":{{"worktree":"{}","programs":["/bin/sh"],"max_deadline_ms":600000,
"max_output_bytes":1048576}}}}]}})",
            work().string()));
    spill(bundle / "main.lua", R"(local input = json.decode(workflow.input())
local argv = { "sh", "step.sh", input.tag }
for _, word in ipairs(input.argv) do argv[#argv + 1] = word end
local options = {}
if input.heavy then options = { uses = { heavy = 1 } } end
local result = json.decode(workflow.activity("step", "centurion.check@1", json.encode({ name = "step", argv = argv }), options))
if not result.passed then
  return workflow.fail(json.encode({ code = "step_failed", output = result.stdout.text .. result.stderr.text }))
end
return workflow.complete(json.encode({ output = result.stdout.text .. result.stderr.text }))
)");
  }

  // Starts a run of the step, which by default waits until the test releases its tag.
  auto start(std::string const& tag, bool heavy, std::vector<std::string> argv = {}, std::string const& workflow = "pooled") const
      -> std::string {
    if (argv.empty()) {
      argv = {"sh", "hold.sh", tag + ".go"};
    }
    auto words = std::string{};
    for (auto const& word : argv) {
      words += std::format("{}\"{}\"", words.empty() ? "" : ",", word);
    }
    auto const [code, text] = cli({"--json", "run", "start", workflow, "--input",
                                   std::format(R"({{"tag":"{}","heavy":{},"argv":[{}]}})", tag, heavy, words)});
    INFO(text);
    REQUIRE(code == 0);
    auto       found = std::smatch{};
    auto const id    = std::regex{"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"};
    REQUIRE(std::regex_search(text, found, id));
    return found.str();
  }

  // Makes the work directory a git repository, as the agent's and the read capability's grants need.
  auto make_repository() const -> void {
    auto const command = std::format("cd '{}' && git init -q -b main && git add -A && git -c user.name=t "
                                     "-c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init",
                                     work().string());
    REQUIRE(std::system(command.c_str()) == 0);
  }

  // A `claude` that is the shared fake, logging its calls to the returned file.
  [[nodiscard]] auto fake_claude() const -> std::pair<fs::path, fs::path> {
    auto const script = _root / "claude";
    auto const log    = _root / "claude.log";
    spill(script, std::format("#!/bin/sh\nFAKE_CLAUDE_LOG='{}' exec '{}' \"$@\"\n", log.string(), CENTURION_FAKE_CLAUDE));
    fs::permissions(script, fs::perms::owner_all);
    return {script, log};
  }

  [[nodiscard]] auto root() const -> fs::path const& {
    return _root;
  }

  // The id in a `run start --json` answer.
  [[nodiscard]] auto started(std::string const& workflow, std::string const& input = "{}") const -> std::string {
    auto const [code, text] = cli({"--json", "run", "start", workflow, "--input", input});
    INFO(text);
    REQUIRE(code == 0);
    auto found = std::smatch{};
    REQUIRE(std::regex_search(text, found, std::regex{"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"}));
    return found.str();
  }

  // What `run show --json` says once the run has ended.
  [[nodiscard]] auto ended(std::string const& run) const -> std::string {
    auto shown = std::string{};
    REQUIRE(eventually([&] {
      shown = cli({"--json", "run", "show", run}).second;
      return shown.contains("\"completed\"") || shown.contains("\"failed\"");
    }));
    return shown;
  }
};

} // namespace

TEST_CASE("heavy steps take turns at capacity 1, and a light step does not wait", "[pool][e2e]") {
  auto const at = home{};
  at.install();
  auto const first = at.start("a", true);
  REQUIRE(at.logged("a start"));
  auto const second = at.start("b", true);
  auto const light  = at.start("c", false, {"true"});
  CHECK(at.ended(light).contains("\"completed\""));
  auto const listed = at.cli({"pool", "list", "--json"}).second;
  CHECK(listed.contains(first));
  CHECK(eventually([&] { return at.cli({"pool", "list", "--json"}).second.contains(second); }));
  CHECK_FALSE(at.log().contains("b start"));
  at.release("a");
  REQUIRE(at.logged("b start"));
  CHECK(at.log().find("a end") < at.log().find("b start"));
  at.release("b");
  CHECK(at.ended(first).contains("\"completed\""));
  CHECK(at.ended(second).contains("\"completed\""));
}

TEST_CASE("at capacity 2 two heavy steps run together", "[pool][e2e]") {
  auto const at = home{2};
  at.install();
  auto const first  = at.start("a", true);
  auto const second = at.start("b", true);
  REQUIRE(at.logged("a start"));
  REQUIRE(at.logged("b start"));
  CHECK_FALSE(at.log().contains("end"));
  CHECK(at.cli({"pool", "list"}).second.contains("2 of 2"));
  at.release("a");
  at.release("b");
  CHECK(at.ended(first).contains("\"completed\""));
  CHECK(at.ended(second).contains("\"completed\""));
}

TEST_CASE("pool run gives the command its streams and status, and writes nothing to stdout itself", "[pool][e2e]") {
  auto const at  = home{};
  auto const ran = at.spawn({"pool", "run", "--", "sh", "-c", "echo out; echo err >&2; pwd; exit 7", "--json"});
  CHECK(finish(ran.child_) == 7);
  CHECK(slurp(ran.out_) == std::format("out\n{}\n", fs::current_path().string()));
  CHECK(slurp(ran.err_) == "err\n");

  auto const unknown = at.spawn({"pool", "run", "--pool", "nope", "--", "sh", "-c", "echo ran"});
  CHECK(finish(unknown.child_) == 125);
  CHECK(slurp(unknown.out_).empty());
  CHECK(slurp(unknown.err_).contains("the command was not run"));
}

TEST_CASE("pool run and a run's step take turns, in both directions", "[pool][e2e]") {
  auto const at = home{};
  at.install();
  auto const outside = at.spawn(
      {"pool", "run", "--", "sh", "-c", std::format("cd '{}' && sh step.sh outside sh hold.sh outside.go", at.work().string())});
  REQUIRE(at.logged("outside start"));
  auto const run = at.start("a", true);
  CHECK(eventually([&] { return at.cli({"pool", "list", "--json"}).second.contains(run); }));
  CHECK_FALSE(at.log().contains("a start"));
  at.release("outside");
  CHECK(finish(outside.child_) == 0);
  REQUIRE(at.logged("a start"));

  auto const behind = at.spawn({"pool", "run", "--", "echo", "after"});
  CHECK(eventually([&] { return slurp(behind.err_).contains(std::format("a step of run {}", run)); }));
  CHECK(slurp(behind.out_).empty());
  at.release("a");
  CHECK(finish(behind.child_) == 0);
  CHECK(slurp(behind.out_) == "after\n");
}

TEST_CASE("inside a step or a pool run that holds the slot, pool run does not wait", "[pool][e2e]") {
  auto const at = home{};
  at.install();
  auto const run   = at.start("a", true, {CENTURION_BIN, "pool", "run", "--", "echo", "nested"});
  auto const shown = at.ended(run);
  INFO(shown);
  CHECK(shown.contains("\"completed\""));
  CHECK(shown.contains("nested"));

  auto const twice = at.spawn({"pool", "run", "--", CENTURION_BIN, "pool", "run", "--", "echo", "twice"});
  CHECK(finish(twice.child_) == 0);
  CHECK(slurp(twice.out_) == "twice\n");
}

TEST_CASE("a lease kept past its holder does not let a command jump the line", "[pool][e2e]") {
  auto const at   = home{};
  auto const kept = at.spawn({"pool", "run", "--", "sh", "-c", "cat \"$CENTURION_POOL_LEASE\"; echo \"$CENTURION_POOL_LEASE\""});
  REQUIRE(finish(kept.child_) == 0);
  auto const text = slurp(kept.out_);
  // The file's lines, then its path.
  auto const lease = text.substr(text.rfind("\n/") + 1);
  auto const path  = lease.substr(0, lease.find('\n'));
  CHECK_FALSE(fs::exists(path));

  auto const holder = at.spawn({"pool", "run", "--", "sh", at.work().string() + "/hold.sh", at.work().string() + "/a.go"});
  CHECK(eventually([&] { return at.cli({"pool", "list"}).second.contains("1 of 1"); }));
  auto const stale = variable{"CENTURION_POOL_LEASE", path};
  auto const waits = at.spawn({"pool", "run", "--", "true"});
  CHECK(eventually([&] { return slurp(waits.err_).contains("waiting for a slot"); }));
  // Ctrl-C while it waits leaves the line.
  ::kill(waits.child_, SIGINT);
  CHECK(finish(waits.child_) == 128 + SIGINT);
  CHECK(eventually([&] { return !at.cli({"pool", "list", "--json"}).second.contains("\"label\":\"true\""); }));
  at.release("a");
  CHECK(finish(holder.child_) == 0);
}

TEST_CASE("pool run passes a signal on to its command and gives the slot back", "[pool][e2e]") {
  auto const at  = home{};
  auto const ran = at.spawn({"pool", "run", "--", "sh", "-c",
                             std::format("trap 'exit 3' TERM; touch '{}/up'; while :; do sleep 0.05; done", at.work().string())});
  REQUIRE(eventually([&] { return fs::exists(at.work() / "up"); }));
  ::kill(ran.child_, SIGTERM);
  CHECK(finish(ran.child_) == 3);
  CHECK(at.cli({"pool", "list"}).second.contains("0 of 1"));
}

TEST_CASE("a command goes on, with a warning, when the daemon that holds its slot is killed", "[pool][e2e]") {
  auto const at  = home{};
  auto const ran = at.spawn({"pool", "run", "--", "sh", at.work().string() + "/hold.sh", at.work().string() + "/a.go"});
  auto const up  = [&] { return at.cli({"pool", "list"}).second.contains("1 of 1"); };
  REQUIRE(eventually(up));
  auto const served = at.daemon(); // the daemon this case's `pool run` started
  REQUIRE(served > 0);
  ::kill(served, SIGKILL);
  CHECK(eventually([&] { return slurp(ran.err_).contains("warning: the slot of pool heavy is lost"); }));
  at.release("a");
  CHECK(finish(ran.child_) == 0);
}

TEST_CASE("the workflow library takes `uses` on an agent call, and refuses it on a parallel item", "[pool][e2e]") {
  auto const at = home{};
  REQUIRE(at.install_script("asks", R"(local wf = require("centurion.workflow")
wf.agent("hello", { model = "haiku", uses = { heavy = 1 } })
return workflow.complete(json.encode({}))
)")
              .first == 0);
  REQUIRE(at.install_script("fans", R"(local wf = require("centurion.workflow")
local ok, why = pcall(wf.parallel, { function() return "hello", { model = "haiku", uses = { heavy = 1 } } end })
return workflow.complete(json.encode({ ok = ok, why = tostring(why) }))
)")
              .first == 0);
  auto const fanned = at.cli({"--json", "run", "start", "fans", "--input", "{}"}).second;
  auto       found  = std::smatch{};
  REQUIRE(std::regex_search(fanned, found, std::regex{"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"}));
  CHECK(at.ended(found.str()).contains("uses is not supported on a parallel item"));

  auto const holder = at.spawn({"pool", "run", "--", "sh", at.work().string() + "/hold.sh", at.work().string() + "/a.go"});
  CHECK(eventually([&] { return at.cli({"pool", "list"}).second.contains("1 of 1"); }));
  auto const asked = at.cli({"--json", "run", "start", "asks", "--input", "{}"}).second;
  REQUIRE(std::regex_search(asked, found, std::regex{"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"}));
  auto const run = found.str();
  // The call waits for the slot under its run: the option reached the activity.
  CHECK(eventually([&] { return at.cli({"pool", "list", "--json"}).second.contains(run); }));
  at.release("a");
  CHECK(finish(holder.child_) == 0);
  // It holds no grant, so it fails once it runs.
  CHECK(at.ended(run).contains("\"failed\""));
}

TEST_CASE("a workflow installed from a workflow folder keeps its manifest's pools", "[pool][e2e]") {
  auto const at = home{};
  at.offer_in_folder();
  auto const holder = at.spawn({"pool", "run", "--", "sh", at.work().string() + "/hold.sh", at.work().string() + "/b.go"});
  CHECK(eventually([&] { return at.cli({"pool", "list"}).second.contains("1 of 1"); }));
  auto const run = at.start("a", true, {"true"}, "acme/pooled");
  CHECK(eventually([&] { return at.cli({"pool", "list", "--json"}).second.contains(run); }));
  at.release("b");
  CHECK(finish(holder.child_) == 0);
  auto const shown = at.ended(run);
  INFO(shown);
  CHECK(shown.contains("\"completed\""));
}

TEST_CASE("a pool run inside a pool run of another pool still uses the slots its outer holder has", "[pool][e2e]") {
  auto const at = home{};
  at.configure("[pools]\ngpu = 1\n");
  auto const out = at.spawn({"pool", "run", "--", CENTURION_BIN, "pool", "run", "--pool", "gpu", "--", CENTURION_BIN, "pool",
                             "run", "--", "echo", "inner"});
  CHECK(finish(out.child_) == 0);
  CHECK(slurp(out.out_) == "inner\n");

  at.install();
  auto const run = at.start(
      "a", true,
      {CENTURION_BIN, "pool", "run", "--pool", "gpu", "--", CENTURION_BIN, "pool", "run", "--", "echo", "from-the-step"});
  auto const shown = at.ended(run);
  INFO(shown);
  CHECK(shown.contains("\"completed\""));
  CHECK(shown.contains("from-the-step"));
}

TEST_CASE("pool run runs its command where the lease cannot be written beside the database", "[pool][e2e]") {
  auto const at = home{};
  // A file in the directory's place, as a sandbox that denies the write.
  spill(at.database().string() + ".leases", "");
  fs::create_directory(at.root() / "tmp");
  {
    auto const temporary = variable{"TMPDIR", (at.root() / "tmp").string()};
    auto const nested    = at.spawn({"pool", "run", "--", CENTURION_BIN, "pool", "run", "--", "echo", "inner"});
    CHECK(finish(nested.child_) == 0);
    CHECK(slurp(nested.out_) == "inner\n");

    at.install();
    auto const run   = at.start("a", true, {CENTURION_BIN, "pool", "run", "--", "echo", "from-the-step"});
    auto const shown = at.ended(run);
    INFO(shown);
    CHECK(shown.contains("from-the-step"));
  }
  // With nowhere at all, the command still runs.
  auto const nowhere = variable{"TMPDIR", at.database().string() + ".leases"};
  auto const ran     = at.spawn({"pool", "run", "--", "echo", "ran"});
  CHECK(finish(ran.child_) == 0);
  CHECK(slurp(ran.out_) == "ran\n");
  CHECK(slurp(ran.err_).contains("warning: cannot write a pool lease"));
}

TEST_CASE("waiting for a run from inside a holder of a pool warns at once", "[pool][e2e]") {
  auto const at = home{};
  at.install();
  auto const ran = at.spawn({"pool", "run", "--", CENTURION_BIN, "run", "start", "pooled", "--input",
                             R"({"tag":"a","heavy":false,"argv":["true"]})", "--wait", "--timeout", "60"});
  CHECK(finish(ran.child_) == 0);
  CHECK(slurp(ran.err_).contains("warning: this waits for a run while holding pool heavy, all of it"));
  CHECK(slurp(ran.err_).contains("neither ends"));
  auto const outside = at.spawn(
      {"run", "start", "pooled", "--input", R"({"tag":"b","heavy":false,"argv":["true"]})", "--wait", "--timeout", "60"});
  CHECK(finish(outside.child_) == 0);
  CHECK_FALSE(slurp(outside.err_).contains("warning: this waits"));
}

TEST_CASE("wf.model and wf.tool_loop take `uses`", "[pool][e2e]") {
  auto const at     = home{};
  auto const script = [](std::string_view call) {
    return std::format(R"(local wf = require("centurion.workflow")
local request = {{ vendor = "claude", model = "haiku", effort = "low", deadline_ms = 60000, max_budget_usd = 0.1,
  uses = {{ heavy = 1 }}, messages = {{ {{ role = "user", content = {{ {{ type = "text", text = "hello" }} }} }} }} }}
{}
return workflow.complete(json.encode({{}}))
)",
                       call);
  };
  REQUIRE(at.install_script("models", script("wf.model(request)")).first == 0);
  REQUIRE(at.install_script("loops", script("wf.tool_loop(request)")).first == 0);
  auto const holder = at.spawn({"pool", "run", "--", "sh", at.work().string() + "/hold.sh", at.work().string() + "/a.go"});
  CHECK(eventually([&] { return at.cli({"pool", "list"}).second.contains("1 of 1"); }));
  auto const first  = at.started("models");
  auto const second = at.started("loops");
  for (auto const& run : {first, second}) {
    CHECK(eventually([&] { return at.cli({"pool", "list", "--json"}).second.contains(run); }));
  }
  at.release("a");
  CHECK(finish(holder.child_) == 0);
  // They hold no grant, so they fail once they run.
  CHECK(at.ended(first).contains("\"failed\""));
  CHECK(at.ended(second).contains("\"failed\""));
}

#ifdef CENTURION_IMPULSOR_SESSION

TEST_CASE("an agent call is given its step's lease, and a tool of wf.tool takes its `uses`", "[pool][e2e]") {
  auto const at = home{};
  spill(at.work() / "README.md", "Teal is the colour.\n");
  at.make_repository();
  auto const [claude, log] = at.fake_claude();
  auto const program       = variable{"CENTURION_CLAUDE", claude.string()};
  auto const worktrees     = variable{"CENTURION_WORKTREES", (at.root() / "worktrees").string()};
  auto const repository    = std::format(R"("{}")", at.work().string());

  REQUIRE(
      at.install_script(
            "agent", R"(local wf = require("centurion.workflow")
local answer, reply = wf.agent("ok-text", { model = "haiku", effort = "low", max_budget_usd = 0.5, deadline_ms = 60000,
  uses = { heavy = 1 } })
return workflow.complete(json.encode({ outcome = reply.outcome }))
)",
            std::format(R"({{"capability":"agent.run","limits":{{"repository":{},"vendors":["claude"],"models":["haiku"],)"
                        R"("efforts":["low"],"tools":["Read","Grep","Glob"],"max_budget_usd":0.5,"max_deadline_ms":120000}}}})",
                        repository))
          .first == 0);
  auto const agent = at.ended(at.started("agent"));
  INFO(agent);
  CHECK(agent.contains("\"completed\""));
  auto const logged = slurp(log);
  CHECK(logged.contains("CENTURION_POOL_LEASE=" + at.database().string() + ".leases/"));
  CHECK(logged.contains("CENTURION_POOL_DATABASE=" + at.database().string()));

  REQUIRE(at.install_script(
                "tooled", R"(local wf = require("centurion.workflow")
local read = wf.tool({ name = "read_file", description = "reads a file", activity = "centurion.read_file@1",
  input_schema = wf.tools.read_file.input_schema, uses = { heavy = 1 } })
wf.tool_loop({ vendor = "claude", model = "sonnet", effort = "low", deadline_ms = 60000, max_budget_usd = 0.4,
  messages = { { role = "user", content = { { type = "text", text = "Read it. @turn:turn-read" } } } },
  tools = { read } }, { max_turns = 1 })
return workflow.complete(json.encode({}))
)",
                std::format(R"({{"capability":"turn.call","limits":{{"vendors":["claude"],"models":{{"claude":["sonnet"]}},)"
                            R"("efforts":{{"claude":["low"]}},"max_budget_usd":0.5,"max_deadline_ms":120000}}}},)"
                            R"({{"capability":"workspace.read","limits":{{"repository":{}}}}})",
                            repository))
              .first == 0);
  auto const holder = at.spawn({"pool", "run", "--", "sh", at.work().string() + "/hold.sh", at.work().string() + "/a.go"});
  CHECK(eventually([&] { return at.cli({"pool", "list"}).second.contains("1 of 1"); }));
  // The turn states nothing and runs; the tool the model asks for waits for its slot.
  auto const run = at.started("tooled");
  CHECK(eventually([&] { return at.cli({"pool", "list", "--json"}).second.contains(run); }));
  at.release("a");
  CHECK(finish(holder.child_) == 0);
  static_cast<void>(at.ended(run));
}

#endif

TEST_CASE("the warning for waiting inside a holder claims no hang while the pool has a slot left", "[pool][e2e]") {
  auto const at = home{2};
  at.install();
  auto const ran = at.spawn({"pool", "run", "--", CENTURION_BIN, "run", "start", "pooled", "--input",
                             R"({"tag":"a","heavy":true,"argv":["true"]})", "--wait", "--timeout", "60"});
  CHECK(finish(ran.child_) == 0);
  CHECK(slurp(ran.err_).contains("may wait for a slot of it"));
  CHECK_FALSE(slurp(ran.err_).contains("neither ends"));
}

TEST_CASE("a holder that loses its slot does not cut the way to the slots held above it", "[pool][e2e]") {
  auto const at    = home{};
  auto const other = (at.root() / "h" / "data" / "other.db").string();
  auto const up    = (at.work() / "up").string();
  auto const go    = (at.work() / "a.go").string();
  auto const inner =
      std::format("touch '{}'; sh '{}/hold.sh' '{}'; '{}' pool run -- echo inner", up, at.work().string(), go, CENTURION_BIN);
  auto const ran = at.spawn({"pool", "run", "--", CENTURION_BIN, "--database", other, "pool", "run", "--", "sh", "-c", inner});
  REQUIRE(eventually([&] { return fs::exists(up); }));
  auto const served = engine::transport::served_by(other).value_or(0); // the daemon this case's `pool run` started
  REQUIRE(served > 0);
  ::kill(served, SIGKILL);
  CHECK(eventually([&] { return slurp(ran.err_).contains("is lost"); }));
  at.release("a");
  CHECK(finish(ran.child_) == 0);
  CHECK(slurp(ran.out_) == "inner\n");
}
