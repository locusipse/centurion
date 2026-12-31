// `centurion.check@1` through the command tree, as the binary composes it: Centurion's registry with the process
// install applied. It runs the supervisor's fixture tool in a temporary worktree; no shell beyond /bin/sh for the
// plugin's example, no network and no vendor binary.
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

constexpr auto fixture = std::string_view{CENTURION_SUPERVISOR_FIXTURE};

auto quote(std::string_view text) -> std::string {
  auto result = std::string{"\""};
  for (auto const c : text) {
    if (c == '"' || c == '\\') {
      result += '\\';
    }
    result += c;
  }
  return result + '"';
}

auto read(fs::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// A temporary directory holding a worktree, and a runtime built the way `centurion`'s main builds it.
class bench {
  fs::path                         _root;
  engine::async::thread_executor   _executor;
  engine::runtime::runtime_options _options;

public:
  /// @param with_install Whether the process install is applied, as in the binary.
  explicit bench(bool with_install = true) {
    auto pattern = (fs::temp_directory_path() / "centurion-check-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    fs::create_directories(worktree());
    auto extensions = centurion::host::make_extensions(_executor);
    REQUIRE(extensions.has_value());
    REQUIRE(centurion::host::add_store_activity(**extensions).has_value());
    REQUIRE(centurion::host::add_store_read_activity(**extensions).has_value());
    _options = ungated(centurion::host::runtime_options(_root / "centurion.db", *extensions));
    if (with_install) {
      // The run's `HOME` is made beside the place a run's worktree would be.
      auto installed =
          centurion::process::install(**extensions, _options,
                                      {.worktree_for_root_run_ = centurion::host::worktree_resolver(
                                           centurion::capabilities::agent_run::options{.worktrees_root_ = _root / "worktrees"})});
      REQUIRE(installed.has_value());
    }
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto root() const -> fs::path {
    return _root;
  }
  [[nodiscard]] auto worktree() const -> fs::path {
    return _root / "wt";
  }

  /// Runs `centurion --database <db> <words...>`.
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

  /// A `process.exec` grant of @p programs in the worktree.
  [[nodiscard]] auto grant(std::vector<std::string> const& programs) const -> std::string {
    auto list = std::string{};
    for (auto const& program : programs) {
      list += (list.empty() ? "" : ",") + quote(program);
    }
    return std::format(
        R"([{{"capability":"process.exec","limits":{{"worktree":{},"programs":[{}],"max_deadline_ms":60000,"max_output_bytes":65536}}}}])",
        quote(worktree().string()), list);
  }

  /// The manifest of a bundle named @p name that takes the fixture's path as input, with @p grants.
  [[nodiscard]] static auto manifest(std::string const& name, std::string const& grants) -> std::string {
    return std::format(
        R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5",)"
        R"("engine_version":"lua-5.5-v7","input_contract":{{"schema_version":1,)"
        R"("additional_properties":false,"required":{{"fixture":"string"}}}},)"
        R"("authorized_principals":["local"],"needs":{}}})",
        name, grants);
  }

  /// Writes the script that runs the fixture twice through `centurion.check@1`, and returns its path.
  [[nodiscard]] auto script() const -> fs::path {
    auto const path = _root / "check_twice.lua";
    write(path, R"lua(
local input = json.decode(workflow.input())
local function check(key, name, argv)
  return json.decode(workflow.activity(key, "centurion.check@1", json.encode({ name = name, argv = argv })))
end
local ok = check("ok", "fine", { input.fixture, "--exit", "0" })
local bad = check("bad", "broken", { input.fixture, "--err", "fail", "--exit", "1" })
return workflow.complete(json.encode({ ok = ok, bad = bad }))
)lua");
    return path;
  }

  [[nodiscard]] auto run_script(std::string const& grants) const -> outcome {
    auto const input = std::format(R"({{"fixture":{}}})", quote(fixture));
    auto       words = std::vector<std::string>{"--json",           "script",     "run",     script().string(),
                                                "--engine-version", "lua-5.5-v7", "--input", input,
                                                "--wait",           "--timeout",  "30"};
    if (!grants.empty()) {
      words.insert(words.end(), {"--grants", grants});
    }
    return cli(std::move(words));
  }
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

} // namespace

TEST_CASE("an installed bundle runs centurion.check twice under a process.exec grant", "[check]") {
  auto const space  = bench{};
  auto const bundle = space.root() / "twice";
  write(bundle / "main.lua", read(space.script()));
  write(bundle / "bundle.json", space.manifest("check-twice", space.grant({std::string{fixture}})));
  auto const installed = space.cli({"bundle", "install", bundle.string()});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);

  auto const input = std::format(R"({{"fixture":{}}})", quote(fixture));
  auto const ran = space.cli({"--json", "run", "start", "check-twice", "--input", input, "--wait", "--timeout", "30", "--local"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(string_at(result, "/status") == "completed");
  CHECK(string_at(result, "/result/ok/name") == "fine");
  CHECK(bool_at(result, "/result/ok/passed"));
  CHECK_FALSE(bool_at(result, "/result/ok/timed_out"));
  CHECK_FALSE(bool_at(result, "/result/bad/passed"));
  CHECK(string_at(result, "/result/bad/name") == "broken");
  CHECK(string_at(result, "/result/bad/stderr/text") == "fail");

  auto const effects = space.cli({"--json", "run", "effects", string_at(result, "/id")});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  auto const calls = parse(effects.out_);
  CHECK(effects.out_.contains("process.exec"));
  CHECK(effects.out_.contains("run_again"));
  CHECK_FALSE(effects.out_.contains(R"("rule":"once")"));
  auto count = std::size_t{};
  for (auto at = effects.out_.find(R"("capability":"process.exec")"); at != std::string::npos;
       at      = effects.out_.find(R"("capability":"process.exec")", at + 1)) {
    ++count;
  }
  CHECK(count == 2);
}

TEST_CASE("a script that runs a command under a process.exec grant is refused at the first call", "[check]") {
  auto const space = bench{};
  auto const ran   = space.run_script(space.grant({std::string{fixture}}));
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("exec_admission_refused"));
  CHECK_FALSE((ran.out_ + ran.err_).contains("fine"));
}

TEST_CASE("a run without the process.exec grant fails the activity", "[check]") {
  auto const space = bench{};
  auto const ran   = space.run_script("");
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("capability_not_granted"));
}

TEST_CASE("without the install nothing registers the check activity", "[check]") {
  auto const space = bench{false};
  auto const ran   = space.run_script(space.grant({std::string{fixture}}));
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
}

TEST_CASE("the plugin's example bundle runs against a worktree", "[check][example]") {
  auto const space  = bench{};
  auto const bundle = space.root() / "bundle";
  fs::create_directories(bundle);
  for (auto const* file : {"bundle.json", "main.lua"}) {
    fs::copy_file(fs::path{CENTURION_CHECK_EXAMPLE} / file, bundle / file);
  }
  auto       manifest    = read(bundle / "bundle.json");
  auto const placeholder = std::string{"/absolute/path/to/worktree"};
  REQUIRE(manifest.contains(placeholder));
  manifest.replace(manifest.find(placeholder), placeholder.size(), space.worktree().string());
  write(bundle / "bundle.json", manifest);
  write(space.worktree() / "build.sh", "echo building\n");
  write(space.worktree() / "test.sh", "echo testing\n");

  auto const installed = space.cli({"bundle", "install", bundle.string()});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const ran = space.cli({"--json", "run", "start", "example-check", "--wait", "--timeout", "30", "--local"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(string_at(result, "/status") == "completed");
  CHECK(bool_at(result, "/result/passed"));
  CHECK(string_at(result, "/result/build") == "building\n");
  CHECK(string_at(result, "/result/test") == "testing\n");

  // A failing script is a value the workflow turns into its own failure.
  write(space.worktree() / "test.sh", "echo broken >&2\nexit 3\n");
  auto const again =
      space.cli({"--json", "run", "start", "example-check", "--wait", "--timeout", "30", "--local", "--key", "again"});
  INFO(again.out_ << again.err_);
  CHECK(again.code_ != 0);
  CHECK((again.out_ + again.err_).contains("test_failed"));
}

TEST_CASE("a bundle that grants a vendor agent fails at the start", "[check]") {
  auto const space  = bench{};
  auto const bundle = space.root() / "bundle";
  fs::create_directories(bundle);
  for (auto const* file : {"bundle.json", "main.lua"}) {
    fs::copy_file(fs::path{CENTURION_CHECK_EXAMPLE} / file, bundle / file);
  }
  auto const fake = space.root() / "bin" / "codex";
  write(fake, "#!/bin/sh\nexit 0\n");
  REQUIRE(::chmod(fake.c_str(), 0755) == 0);
  auto manifest = read(bundle / "bundle.json");
  for (auto const& [from, to] : {std::pair{std::string{"/absolute/path/to/worktree"}, space.worktree().string()},
                                 std::pair{std::string{"/bin/sh"}, fake.string()}}) {
    REQUIRE(manifest.contains(from));
    manifest.replace(manifest.find(from), from.size(), to);
  }
  write(bundle / "bundle.json", manifest);

  auto const installed = space.cli({"bundle", "install", bundle.string()});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const ran = space.cli({"--json", "run", "start", "example-check", "--wait", "--timeout", "30", "--local"});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  CHECK((ran.out_ + ran.err_).contains("vendor agent"));
}

// ---------------------------------------------------------------------------------------------------------------------
// `centurion.check@1` in the run's own worktree: the fake claude makes the worktree, and a check
// granted `worktree: {"root_run": true, "repository": ...}` runs in it, through the composition the binary builds.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

/// The registry and options as `main.cpp` composes them for every command that evaluates runs: a local start, `serve` and a
/// continuation. A registry belongs to one open runtime at a time, so a client that runs while a runtime serves gets its own.
struct composition {
  std::shared_ptr<engine::extension::registry> registry_;
  engine::runtime::runtime_options             options_;
};

auto compose(engine::async::executor& executor, fs::path const& database,
             centurion::capabilities::agent_run::options const& agent) -> composition {
  auto made = centurion::host::make_extensions(executor);
  REQUIRE(made.has_value());
  auto out = composition{.registry_ = std::move(*made), .options_ = {}};
  REQUIRE(centurion::host::add_agent_activity(*out.registry_).has_value());
  REQUIRE(centurion::host::add_store_activity(*out.registry_).has_value());
  REQUIRE(centurion::host::add_store_read_activity(*out.registry_).has_value());
  out.options_   = ungated(centurion::host::runtime_options(database, out.registry_, agent));
  auto installed = centurion::process::install(*out.registry_, out.options_,
                                               {.worktree_for_root_run_ = centurion::host::worktree_resolver(agent)});
  REQUIRE(installed.has_value());
  return out;
}

/// A repository, the fake claude, and the composition the binary builds.
class worktree_space {
  fs::path                       _root;
  engine::async::thread_executor _executor;
  engine::async::thread_executor _client_executor;
  composition                    _main;
  composition                    _client;

public:
  worktree_space() {
    auto pattern = (fs::temp_directory_path() / "centurion-root-check-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    fs::create_directories(repository());
    write(repository() / "NOTES.md", "The colour of the sky in this repo is teal.\n");
    REQUIRE(shell("git init -q -b main '" + repository().string() + "' && git -C '" + repository().string() +
                  "' add -A && git -C '" + repository().string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    _main   = compose(_executor, _root / "centurion.db", settings());
    _client = compose(_client_executor, _root / "centurion.db", settings());
  }
  worktree_space(worktree_space const&)                    = delete;
  auto operator=(worktree_space const&) -> worktree_space& = delete;
  ~worktree_space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  [[nodiscard]] auto worktrees() const -> fs::path {
    return _root / "state/worktrees";
  }
  [[nodiscard]] auto options() const -> engine::runtime::runtime_options const& {
    return _main.options_;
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

  /// Installs the bundle: an agent call that edits the worktree, an optional gate, then a check in the same worktree.
  auto install_bundle() const -> void {
    auto const bundle = _root / "bundle";
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"root-check","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
            R"("required":{{"mode":"string"}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"agent.run","limits":{{"repository":{},"vendors":["claude"],"models":["haiku"],)"
            R"("efforts":["low"],"tools":["Read","Grep","Glob"],"max_budget_usd":0.5,"max_deadline_ms":120000}}}},)"
            R"({{"capability":"process.exec","limits":{{"worktree":{{"root_run":true,"repository":{}}},)"
            R"("programs":["/bin/sh"],"max_deadline_ms":60000,"max_output_bytes":65536}}}},)"
            R"({{"capability":"store.put","limits":{{"records":["gate","gate_settlement"]}}}},)"
            R"({{"capability":"store.read","limits":{{"records":["gate_answer","steering_note"]}}}}]}})",
            quote(repository().string()), quote(repository().string())));
    write(bundle / "main.lua", R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())
local function check(key)
  return json.decode(workflow.activity(key, "centurion.check@1", json.encode({
    name = key, argv = { "/bin/sh", "-c", "pwd -P && cat NEW.txt && test -f NOTES.md && git rev-parse --is-inside-work-tree" } })))
end
if input.mode == "early" then
  return workflow.complete(json.encode({ early = check("early") }))
end
wf.agent("edit-files", { max_budget_usd = 0.5, deadline_ms = 60000 })
if input.mode == "gate" then
  local approved = wf.gate("before-check", "the worktree is edited; the check runs after approval")
  if not approved then
    return workflow.fail(json.encode({ code = "rejected", message = "the gate was rejected" }))
  end
end
return workflow.complete(json.encode({ check = check("after-agent") }))
)lua");
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  /// Runs a command with the main composition, or with the client's while a runtime opened from the main one serves.
  [[nodiscard]] auto cli(std::vector<std::string> words, bool as_client = false) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", (_root / "centurion.db").string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application =
        app::make_application(as_client ? _client.options_ : _main.options_, centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  [[nodiscard]] auto start(std::string const& mode, std::string const& key) const -> outcome {
    return cli({"--json", "run", "start", "root-check", "--input", std::format(R"({{"mode":"{}"}})", mode), "--wait", "--timeout",
                "60", "--local", "--key", key});
  }
};

} // namespace

TEST_CASE("a check granted the root run's worktree runs in the worktree the agent made", "[check][worktree]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = worktree_space{};
  space.install_bundle();
  auto const ran = space.start("local", "one");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(string_at(result, "/status") == "completed");
  auto const run = string_at(result, "/id");
  CHECK(bool_at(result, "/result/check/passed"));
  // The directory is the one agent.run made for this root run, and it holds what the agent edited.
  auto const expected = fs::canonical(space.worktrees() / run);
  CHECK(string_at(result, "/result/check/stdout/text") == expected.string() + "\na new file\ntrue\n");
  CHECK(fs::exists(expected / ".git"));
  CHECK_FALSE(fs::is_directory(expected / ".git"));
#endif
}

TEST_CASE("a check that removes new files leaves out of the worktree what its command wrote, and keeps an ignored file",
          "[check]") {
  auto const space = bench{};
  auto       git   = std::string{};
  {
    auto const* path  = std::getenv("PATH");
    auto        parts = std::istringstream{path != nullptr ? path : ""};
    for (auto part = std::string{}; git.empty() && std::getline(parts, part, ':');) {
      if (!part.empty() && fs::exists(fs::path{part} / "git")) {
        git = (fs::path{part} / "git").string();
      }
    }
  }
  REQUIRE_FALSE(git.empty());
  REQUIRE(std::system(("git init -q -b main '" + space.worktree().string() + "'").c_str()) == 0);
  write(space.worktree() / ".git" / "info" / "exclude", "ignored.log\n");
  write(space.worktree() / "kept.txt", "already there\n");
  auto const script = space.root() / "clean.lua";
  write(script, R"lua(
return workflow.complete(workflow.activity("check", "centurion.check@1", json.encode({ name = "writes",
  argv = { "/bin/sh", "-c", "mkdir -p cache && echo one > cache/one.out && echo two > two.out && echo three > ignored.log" },
  remove_new_files = true })))
)lua");
  auto const bundle = space.root() / "clean";
  write(bundle / "main.lua", read(script));
  write(bundle / "bundle.json", space.manifest("check-clean", space.grant({"/bin/sh", git})));
  auto const installed = space.cli({"bundle", "install", bundle.string()});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const ran = space.cli(
      {"--json", "run", "start", "check-clean", "--input", R"({"fixture":"none"})", "--wait", "--timeout", "30", "--local"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(string_at(result, "/result/removed/0") == "cache/one.out");
  CHECK(string_at(result, "/result/removed/1") == "two.out");
  CHECK_FALSE(fs::exists(space.worktree() / "cache" / "one.out"));
  CHECK_FALSE(fs::exists(space.worktree() / "two.out"));
  CHECK(fs::exists(space.worktree() / "kept.txt"));
  CHECK(fs::exists(space.worktree() / "ignored.log"));
}

TEST_CASE("a script the run made is run by centurion.check, from a list the start gives, and its end is kept",
          "[check][script]") {
  auto const space  = bench{};
  auto const bundle = space.root() / "script";
  write(bundle / "main.lua", R"lua(
local input = json.decode(workflow.input())
local function check(key, request)
  return json.decode(workflow.activity(key, "centurion.check@1", json.encode(request)))
end
check("make", { argv = { "/bin/sh", "-c", "mkdir scripts && printf '#!/bin/sh\\necho head; echo the-tail\\n' > scripts/check && chmod +x scripts/check" } })
return workflow.complete(json.encode({ result = check("script", { argv = { input.programs[2] }, output_bytes = 9, output_keep = "end" }) }))
)lua");
  auto manifest = std::format(
      R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"check-script","version":1,"entry":"main.lua","lua_version":"5.5",)"
      R"("engine_version":"lua-5.5-v7","input_contract":{{"schema_version":1,"additional_properties":false,"required":{{"programs":"array"}}}},)"
      R"("authorized_principals":["local"],"needs":[{{"capability":"process.exec","limits":{{"worktree":{},"programs":{{"from_input":"programs"}},"max_deadline_ms":60000,"max_output_bytes":65536}}}}]}})",
      quote(space.worktree().string()));
  write(bundle / "bundle.json", manifest);
  auto const installed = space.cli({"bundle", "install", bundle.string()});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);

  auto const ran = space.cli({"--json", "run", "start", "check-script", "--input",
                              R"({"programs":["/bin/sh","PRJ-1/web:./scripts/check"]})", "--wait", "--timeout", "30", "--local"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(bool_at(result, "/result/result/passed"));
  CHECK(string_at(result, "/result/result/stdout/text") == "the-tail\n");
  CHECK(bool_at(result, "/result/result/stdout/truncated"));
}

TEST_CASE("a held check holds its folder for the git calls around the command too", "[check][lock]") {
  auto const space = bench{};
  auto const seen  = space.root() / "seen";
  auto const git   = space.root() / "bin/git";
  write(git, std::format("#!/bin/sh\n{} --try-lock . >> {}\n", fixture, seen.string()));
  fs::permissions(git, fs::perms::owner_all);
  auto const bundle = space.root() / "held";
  write(bundle / "main.lua", std::format(R"lua(
local input = json.decode(workflow.input())
return workflow.complete(workflow.activity("check", "centurion.check@1",
  json.encode({{ argv = {{ input.fixture, "--exit", "0" }}, remove_new_files = true, hold_folder = true }})))
)lua"));
  write(bundle / "bundle.json", space.manifest("check-held", space.grant({std::string{fixture}, git.string()})));
  REQUIRE(space.cli({"bundle", "install", bundle.string()}).code_ == 0);
  auto const ran = space.cli({"--json", "run", "start", "check-held", "--input",
                              std::format(R"({{"fixture":{}}})", quote(fixture)), "--wait", "--timeout", "30", "--local"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  CHECK(read(seen) == "lock=held\nlock=held\n");
}

TEST_CASE("a held check's git calls take no longer than the call's own time limit", "[check][lock]") {
  auto const space = bench{};
  auto const git   = space.root() / "bin/git";
  write(git, "#!/bin/sh\nexec sleep 20\n");
  fs::permissions(git, fs::perms::owner_all);
  auto const bundle = space.root() / "slow";
  write(bundle / "main.lua", std::format(R"lua(
local input = json.decode(workflow.input())
return workflow.complete(workflow.activity("check", "centurion.check@1",
  json.encode({{ argv = {{ input.fixture, "--exit", "0" }}, remove_new_files = true, hold_folder = true,
                deadline_ms = 500 }})))
)lua"));
  write(bundle / "bundle.json", space.manifest("check-slow", space.grant({std::string{fixture}, git.string()})));
  REQUIRE(space.cli({"bundle", "install", bundle.string()}).code_ == 0);
  auto const began = std::chrono::steady_clock::now();
  auto const ran   = space.cli({"--json", "run", "start", "check-slow", "--input",
                                std::format(R"({{"fixture":{}}})", quote(fixture)), "--wait", "--timeout", "60", "--local"});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK(ran.out_.contains("git_failed"));
  CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{15});
}

TEST_CASE("a check before the first agent call has no worktree and fails without retrying", "[check][worktree]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = worktree_space{};
  space.install_bundle();
  auto const ran = space.start("early", "early");
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("worktree_missing"));
#endif
}

TEST_CASE("the same check passes when a runtime opened as serve opens it continues the run after a gate",
          "[check][worktree][serve]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = worktree_space{};
  space.install_bundle();
  auto const parked = space.start("gate", "gate");
  INFO(parked.out_ << parked.err_);
  auto const waiting = parse(parked.out_);
  CHECK(string_at(waiting, "/status") == "waiting_user");
  auto const run = string_at(waiting, "/id");
  REQUIRE(fs::exists(space.worktrees() / run));

  auto const approved = space.cli({"gate", "approve", run, "--key", "g-1"}, true);
  INFO(approved.out_ << approved.err_);
  REQUIRE(approved.code_ == 0);

  // `serve` opens a runtime from the application's base options, recovers and starts it: nothing else continues a local run.
  auto host = engine::runtime::runtime::open(space.options());
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  REQUIRE(host->start().has_value());
  auto shown = outcome{};
  for (auto tries = 0; tries < 300; ++tries) {
    shown = space.cli({"--json", "run", "show", run}, true);
    if (shown.out_.contains(R"("status":"completed")") || shown.out_.contains(R"("status":"failed")")) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  static_cast<void>(host->stop());
  INFO(shown.out_ << shown.err_);
  auto const done = parse(shown.out_);
  REQUIRE(string_at(done, "/status") == "completed");
  CHECK(bool_at(done, "/result/check/passed"));
  CHECK(string_at(done, "/result/check/stdout/text") == fs::canonical(space.worktrees() / run).string() + "\na new file\ntrue\n");
#endif
}
