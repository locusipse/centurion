// A run started with `delivery start --resume RUN` answers the agent calls of RUN that are unchanged from RUN's recorded results,
// runs every call from the first change on, and finds its worktree as RUN's was after the last call it reused. The runs here
// call the fake claude, so no model is called.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.commands;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.host.resume;
import centurion.process.install;
import centurion.store;

namespace {

// These tests are about something else, so no start is held for the list of folders and programs.
auto ungated(centurion::engine::runtime::runtime_options options) -> centurion::engine::runtime::runtime_options {
  options.start_check_ = {};
  return options;
}

namespace app    = centurion::cmd::centurion;
namespace cap    = centurion::engine::capability;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace st     = centurion::engine::store;

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

auto shell(std::string const& command) -> std::string {
  auto* pipe = ::popen((command + " 2>&1").c_str(), "r");
  REQUIRE(pipe != nullptr);
  auto out    = std::string{};
  auto buffer = std::array<char, 4096>{};
  while (auto const got = std::fread(buffer.data(), 1, buffer.size(), pipe)) {
    out.append(buffer.data(), got);
  }
  ::pclose(pipe);
  while (!out.empty() && out.back() == '\n') {
    out.pop_back();
  }
  return out;
}

auto read(fs::path const& path) -> std::string {
  auto in = std::ifstream{path, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, {}};
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto string_at(std::string const& text, std::string_view pointer) -> std::string {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  auto found = parsed->root().at_pointer(pointer);
  REQUIRE(found.has_value());
  if (auto const plain = found->get<std::string>()) {
    return *plain;
  }
  return json::minify(*found).value_or("");
}

/// A repository, the fake claude and one runtime whose agent and turn calls carry the start's choices and resume wrapper, as the
/// daemon composes it.
class world {
  fs::path                                     _root;
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;
  centurion::capabilities::agent_run::options  _agent;
  bool                                         _with_exec{false};
  std::string _resume_identity; ///< The identity the resume wrapper names, when not the database's own.

  void compose() {
    _options = ungated(centurion::host::runtime_options(database(), _registry, _agent));
    REQUIRE(centurion::host::resume::install(
                _options, {.engine_database_ = database(),
                           .store_file_      = centurion::store::environment_location(database()),
                           .identity_ = _resume_identity.empty() ? centurion::store::identity_of(database()) : _resume_identity,
                           .agent_    = _agent})
                .has_value());
    if (_with_exec) {
      // The command capability and its check activity, as the daemon adds them after the resume wrapper.
      REQUIRE(centurion::process::install(*_registry, _options,
                                          {.worktree_for_root_run_ = centurion::host::worktree_resolver(_agent)})
                  .has_value());
    }
  }

public:
  /// @param with_exec Whether `process.exec` and `centurion.check@1` are installed. They are registered once, so such a world
  ///        is never restarted.
  explicit world(bool with_exec = false) : _with_exec{with_exec} {
    auto pattern = (fs::temp_directory_path() / "centurion-resume-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    write(repository() / "README.md", "Teal is the colour.\n");
    write(repository() / "NOTES.md", "notes\n");
    write(repository() / ".gitignore", "build.log\n");
    auto const git = "git -C '" + repository().string() + "' ";
    REQUIRE(std::system(("git init -q -b main '" + repository().string() + "' && " + git + "add -A && " + git +
                         "-c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init")
                            .c_str()) == 0);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    REQUIRE(centurion::host::add_turn_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_agent_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_workspace_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_take_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_store_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_store_read_activity(*_registry).has_value());
    _agent.claude_ = CENTURION_FAKE_CLAUDE;
    _agent.codex_  = CENTURION_FAKE_CODEX;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    _agent.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    _agent.worktrees_root_ = _root / "state/worktrees";
    _agent.evidence_root_  = _root / "state/evidence";
    _agent.environment_    = {{"FAKE_CLAUDE_LOG", log().string()}, {"FAKE_CODEX_LOG", (_root / "codex.log").string()}};
    compose();
    install_child();
    install_flow("flow", 1, R"(["haiku","sonnet"])");
    install_take_flow();
    if (_with_exec) {
      install_exec_flow();
    }
  }
  world(world const&)                    = delete;
  auto operator=(world const&) -> world& = delete;
  ~world() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  /// A new process: the same database and store, and capabilities that remember nothing of what an earlier process decided.
  void restart() {
    compose();
  }

  /// A new process whose resume wrapper names @p identity as the engine database: the store belongs to another, so a writer
  /// refuses it with a message that names both.
  void restart_naming(std::string identity) {
    _resume_identity = std::move(identity);
    compose();
  }

  /// Runs @p statement on the store, such as one that drops a table the resume wrapper writes.
  void execute_on_store(std::string const& statement) const {
    auto writer = centurion::store::open_writer(centurion::store::environment_location(database()).value(),
                                                centurion::store::identity_of(database()));
    REQUIRE(writer.has_value());
    REQUIRE(sqlite3_exec(writer->native_handle(), statement.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  }

  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto log() const -> fs::path {
    return _root / "fake.log";
  }
  [[nodiscard]] auto states() const -> fs::path {
    return _root / "state/states";
  }
  [[nodiscard]] auto worktree(std::string const& root_run) const -> fs::path {
    return *centurion::capabilities::agent_run::worktree_path(root_run, _agent);
  }
  [[nodiscard]] auto store_of(std::string const& root_run) const -> fs::path {
    return states() / (root_run + ".git");
  }
  /// The refs and the object count of the repository.
  [[nodiscard]] auto repository_state() const -> std::string {
    return shell("git -C '" + repository().string() + "' for-each-ref") + "\n" +
           shell("git -C '" + repository().string() + "' count-objects -v");
  }
  /// The calls the fake claude has logged.
  [[nodiscard]] auto vendor_calls() const -> std::size_t {
    auto file  = std::ifstream{log()};
    auto line  = std::string{};
    auto count = std::size_t{};
    while (std::getline(file, line)) {
      count += line == "call" ? 1 : 0;
    }
    return count;
  }
  /// How often the fake claude was asked for @p model.
  [[nodiscard]] auto launches_with(std::string const& model) const -> std::size_t {
    auto file  = std::ifstream{log()};
    auto line  = std::string{};
    auto count = std::size_t{};
    while (std::getline(file, line)) {
      count += line == "arg=" + model ? 1 : 0;
    }
    return count;
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", database().string()});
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

  /// Starts bundle @p name with @p input as its JSON input and waits until the run ends or waits for a gate.
  [[nodiscard]] auto start_input(std::string const& key, std::string const& input, std::vector<std::string> more = {},
                                 std::string const& name = "flow") const -> outcome {
    auto words = std::vector<std::string>{"--json", "delivery",  "start", name,      "--input", input,
                                          "--wait", "--timeout", "120",   "--local", "--key",   key};
    words.insert(words.end(), more.begin(), more.end());
    return cli(std::move(words));
  }

  /// Starts the chain with @p third as the question of its last call.
  [[nodiscard]] auto start(std::string const& key, std::string const& third, std::vector<std::string> more = {}) const
      -> outcome {
    return start_input(key, R"({"third":")" + third + R"("})", std::move(more));
  }

  /// Approves the one gate of @p run and runs it on, as the process that serves it would, until it ends. Returns its status.
  [[nodiscard]] auto finish(std::string const& run) const -> std::string {
    auto const approved = cli({"gate", "approve", run, "--key", "approve-" + run});
    INFO(approved.out_ << approved.err_);
    REQUIRE(approved.code_ == 0);
    auto host = engine::runtime::runtime::open(_options);
    REQUIRE(host.has_value());
    REQUIRE(host->recover().has_value());
    for (auto tries = 0; tries < 600; ++tries) {
      REQUIRE(host->drain([] { return engine::runtime::utc_now(); }).has_value());
      auto const read = host->workflows().run(run);
      REQUIRE(read.has_value());
      REQUIRE(read->has_value());
      auto const status = (**read).status_;
      if (status == st::run_status::completed) {
        return "completed";
      }
      if (status == st::run_status::failed) {
        return "failed";
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    FAIL("the run did not end");
    return {};
  }

  /// Calls the agent capability once more as the attempt of the call of @p root's tree whose input holds @p needle made it, the
  /// way a process that continues the run does after a restart: the same activity, attempt and place, the bundle's own grant.
  /// A call that the capability answers from the earlier run does not start the fake claude.
  [[nodiscard]] auto call_again(std::string const& root, std::string_view needle,
                                st::workflow_origin granted_by = st::workflow_origin::file) const -> cap::call_outcome {
    auto database = st::database::open(st::options{.path_ = this->database(), .create_ = false});
    REQUIRE(database.has_value());
    auto const effects = st::effect_repository{*database};
    auto const bundles = st::bundle_repository{*database};
    auto       context = cap::capability_context{};
    auto       input   = std::string{};
    for (auto const& row : model_calls(root)) {
      auto const calls = effects.calls(row.caller_run_id_);
      REQUIRE(calls.has_value());
      for (auto const& call : *calls) {
        if (call.activity_id_ == row.activity_id_ && call.input_json_ && call.input_json_->contains(needle)) {
          context.run_id_      = row.caller_run_id_;
          context.activity_id_ = call.activity_id_;
          context.attempt_id_  = call.attempt_id_;
          context.position_    = call.position_;
          input                = *call.input_json_;
        }
      }
    }
    REQUIRE_FALSE(context.run_id_.empty());
    // The attempt's recording is written once: a call made again as the same attempt starts from none.
    for (auto const* extension : {".cast", ".jsonl"}) {
      auto error = std::error_code{};
      fs::remove(_root / "state/evidence" / context.run_id_ / (context.activity_id_ + extension), error);
    }
    context.root_run_id_        = root;
    context.caller_.origin_     = st::workflow_origin::file;
    context.granted_by_.origin_ = granted_by;
    auto const admission        = bundles.admission(root);
    REQUIRE((admission.has_value() && admission->has_value()));
    auto const bundle = bundles.find_by_id((*admission)->bundle_id_);
    REQUIRE((bundle.has_value() && bundle->has_value()));
    auto limits = std::string{};
    for (auto const& grant : (*bundle)->identity_.grants_) {
      if (grant.capability_ == "agent.run") {
        limits = grant.limits_json_;
      }
    }
    auto const implementation =
        std::ranges::find_if(_options.capabilities_, [](auto const& each) { return each->descriptor().name_ == "agent.run"; });
    REQUIRE(implementation != _options.capabilities_.end());
    auto const data   = json::document::parse(input);
    auto const bounds = json::document::parse(limits);
    REQUIRE((data.has_value() && bounds.has_value()));
    auto       executor = engine::async::thread_executor{};
    auto       scope    = engine::async::task_scope{executor};
    auto       result   = std::optional<cap::call_outcome>{};
    auto const consume  = [&]() -> engine::async::task<void> {
      result = co_await (*implementation)->call(context, data->root(), bounds->root());
    };
    REQUIRE(scope.spawn(consume()));
    REQUIRE(scope.join().failures_.empty());
    REQUIRE(result.has_value());
    return std::move(*result);
  }

  [[nodiscard]] auto reader() const {
    auto opened = centurion::store::open_reader(centurion::store::environment_location(database()).value(),
                                                centurion::store::identity_of(database()));
    REQUIRE(opened.has_value());
    REQUIRE(opened->has_value());
    return std::move(*opened);
  }
  [[nodiscard]] auto model_calls(std::string const& root) const -> std::vector<centurion::store::model_call_row> {
    auto read = reader();
    auto rows = centurion::store::model_calls(read->connection_, root);
    REQUIRE(rows.has_value());
    return std::move(*rows);
  }
  [[nodiscard]] auto reused(std::string const& root) const -> std::size_t {
    auto const rows = model_calls(root);
    return static_cast<std::size_t>(std::ranges::count_if(rows, [](auto const& row) { return row.implementation_ == "reuse"; }));
  }
  [[nodiscard]] auto notes(std::string const& root) const -> std::vector<centurion::store::resume_note_row> {
    auto read = reader();
    auto rows = centurion::store::resume_notes(read->connection_, root);
    REQUIRE(rows.has_value());
    return std::move(*rows);
  }
  /// The reasons of the `miss` notes of @p root, in the order they were written.
  [[nodiscard]] auto misses(std::string const& root) const -> std::vector<std::string> {
    auto out = std::vector<std::string>{};
    for (auto const& note : notes(root)) {
      if (note.kind_ == "miss") {
        out.push_back(note.reason_);
      }
    }
    return out;
  }
  [[nodiscard]] auto has_note(std::string const& root, std::string_view kind) const -> bool {
    auto const all = notes(root);
    return std::ranges::any_of(all, [&](auto const& note) { return note.kind_ == kind; });
  }
  /// Rewrites the times at which the states of @p root_run were recorded, as @p time_of says for each state, so that a time can
  /// tie with another or name the wrong order. What was recorded first stays the earlier state, whatever its time says now.
  template <typename Function> void rewrite_recorded_times(std::string const& root_run, Function&& time_of) const {
    auto writer = centurion::store::open_writer(centurion::store::environment_location(database()).value(),
                                                centurion::store::identity_of(database()));
    REQUIRE(writer.has_value());
    for (auto const& row : call_states(root_run)) {
      auto const text = std::format("update call_states set recorded_at_ms = {} where root_run_id = '{}' and run_id = '{}' and "
                                    "activity_id = '{}'",
                                    time_of(row), root_run, row.run_id_, row.activity_id_);
      REQUIRE(sqlite3_exec(writer->native_handle(), text.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    }
  }
  /// Whether the state @p row names holds the file NEW.txt, which the group's writer adds: a state without it was recorded
  /// before the writer ended.
  static auto holds_new_file(centurion::store::call_state_row const& row) -> bool {
    return holds_file(row, "NEW.txt");
  }
  /// Whether the state @p row names holds the file @p name.
  static auto holds_file(centurion::store::call_state_row const& row, std::string_view name) -> bool {
    return shell("git --git-dir='" + row.store_path_ + "' cat-file -e " + row.state_commit_ + ":" + std::string{name} +
                 " && echo yes") == "yes";
  }
  /// The state the call of @p root's tree whose input holds @p needle recorded; none when it recorded none.
  [[nodiscard]] auto state_of(std::string const& root, std::string_view needle) const
      -> std::optional<centurion::store::call_state_row> {
    auto database = st::database::open(st::options{.path_ = this->database(), .create_ = false});
    REQUIRE(database.has_value());
    auto const effects = st::effect_repository{*database};
    for (auto const& row : call_states(root)) {
      auto const calls = effects.calls(row.run_id_, row.activity_id_);
      REQUIRE(calls.has_value());
      if (std::ranges::any_of(*calls, [&](auto const& call) { return call.input_json_ && call.input_json_->contains(needle); })) {
        return row;
      }
    }
    return std::nullopt;
  }
  [[nodiscard]] auto call_states(std::string const& root) const -> std::vector<centurion::store::call_state_row> {
    auto read = reader();
    auto rows = centurion::store::call_states(read->connection_, root);
    REQUIRE(rows.has_value());
    return std::move(*rows);
  }

  /// Installs the bundle `flow` or another of the same script under @p name at @p version, granting claude the models in
  /// @p models, a JSON array. The script's mode is its input's `mode`: `chain` (three calls in a row: the first edits files, the
  /// second answers, the third asks the input's `third`), `gated` (a gate between the first and the second call) or
  /// `parallel` (three items as a parallel group, whose questions are the input's `p1`, `p2` and `p3`, the third by default a
  /// writer, then the call that asks `third`).
  /// Other input keys change what a call asks: `model`, `budget`, `deadline`, `tools` (`read`), `schema` (a property name) and
  /// `isolation` (the items of a parallel group each run in a worktree of their own).
  /// With `changes` set, the run ends by reading the shared worktree's changes.
  void install_flow(std::string const& name, int version, std::string const& models) const {
    auto const bundle = _root / (name + "-" + std::to_string(version));
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":["centurion-agent-call@5","centurion-agent-call@6"],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"{}","version":{},"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
            R"("required":{{}}}},"authorized_principals":["local","mallory"],"needs":[)"
            R"({{"capability":"agent.run","limits":{{"repository":"{}","vendors":["claude"],)"
            R"("models":{{"claude":{}}},"efforts":{{"claude":["low"]}},"tools":["Read","Edit","Write"],)"
            R"("max_budget_usd":1,"max_deadline_ms":120000,"isolated_worktrees":4}}}},)"
            R"({{"capability":"workspace.changes","limits":{{"repository":"{}"}}}},)"
            R"({{"capability":"workspace.take","limits":{{"repository":"{}"}}}},)"
            R"({{"capability":"store.put","limits":{{"records":["gate","gate_settlement"]}}}},)"
            R"({{"capability":"store.read","limits":{{"records":["gate_answer","steering_note"]}}}}]}})",
            name, version, repository().string(), models, repository().string(), repository().string()));
    write(bundle / "main.lua", R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())
local mode = input.mode or "chain"

local function options(with_schema)
  local tools = { "Read", "Edit", "Write" }
  if input.tools == "read" then tools = { "Read" } end
  local out = { vendor = "claude", model = input.model or "haiku", effort = "low", tools = tools,
                max_budget_usd = input.budget or 0.5, deadline_ms = input.deadline or 60000 }
  if with_schema and input.schema then
    out.schema = { type = "object", properties = { [input.schema] = { type = "string" } } }
  end
  return out
end

local first = input.first or "Edit the notes. edit-files"
local second = input.second or "Summarise README.md. ok-text"
local third = (input.third or "Summarise src.") .. (input.schema and " ok-schema" or " ok-text")
local answers = {}
local taken = nil
local again = nil

if mode == "parallel" then
  local function item_options()
    local out = options()
    if input.isolation then out.isolation = "worktree" end
    return out
  end
  local results = wf.parallel({
    function() return input.p1 or "Summarise README.md. ok-text", item_options() end,
    function() return input.p2 or "Summarise NOTES.md. ok-text", item_options() end,
    function() return input.p3 or "Edit the notes. edit-files", item_options() end,
  })
  -- A call that did not complete leaves a nil slot: a placeholder keeps the answers a list.
  answers[1] = results[1] or "failed"
  answers[2] = results[2] or "failed"
  answers[3] = results[3] or "failed"
else
  if input.skip_first then
    -- A call of another kind stands in the first agent call's place: the calls after it keep their keys.
    wf.changes("skipped")
    answers[1] = "skipped"
  else
    -- `isolate_first` runs the first call in a worktree of its own, `take` brings its kept work into the root's worktree, and
    -- `skip_take` stands a call of another kind in the take's place so that the calls after it keep their keys.
    local first_options = options()
    if input.isolate_first then first_options.isolation = "worktree" end
    local _, one = wf.agent(first, first_options)
    answers[1] = one
    if input.take then
      taken = wf.take(one.workspace)
      -- The work is in the worktree already: the second take changes nothing.
      if input.take_twice then again = wf.take(one.workspace) end
    elseif input.skip_take then
      wf.changes("skipped take")
    end
  end
  if mode == "gated" then wf.gate("hold", "wait here") end
  local _, two = wf.agent(second, options())
  answers[2] = two
end
local _, three = wf.agent(third, options(true))
answers[mode == "parallel" and 4 or 3] = three
local out = { answers = answers, taken = taken, again = again }
if input.changes then out.changes = wf.changes("end") end
return workflow.complete(json.encode(out))
)lua");
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  /// The calls of capability @p name that the run @p run made itself, as the effect log has them.
  [[nodiscard]] auto effect_calls(std::string const& run, std::string_view name) const -> std::vector<st::capability_call> {
    auto database = st::database::open(st::options{.path_ = this->database(), .create_ = false});
    REQUIRE(database.has_value());
    auto const effects = st::effect_repository{*database};
    auto const calls   = effects.calls(run);
    REQUIRE(calls.has_value());
    auto out = std::vector<st::capability_call>{};
    std::ranges::copy_if(*calls, std::back_inserter(out), [&](auto const& call) { return call.capability_ == name; });
    return out;
  }

  /// Installs the bundle `take-flow`: an isolated call that keeps its work, then a group of two items run through the child
  /// bundle `take-child`, whose first item takes that work and whose second asks `p2` in the shared worktree, then a last call
  /// that asks `third`.
  void install_take_flow() const {
    auto const grants =
        std::format(R"({{"capability":"agent.run","limits":{{"repository":"{0}","vendors":["claude"],)"
                    R"("models":{{"claude":["haiku"]}},"efforts":{{"claude":["low"]}},"tools":["Read","Edit","Write"],)"
                    R"("max_budget_usd":1,"max_deadline_ms":120000,"isolated_worktrees":4}}}},)"
                    R"({{"capability":"workspace.take","limits":{{"repository":"{0}"}}}})",
                    repository().string());
    auto const child = _root / "take-child";
    write(
        child / "bundle.json",
        R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"needs":[],"name":"take-child","version":1,"entry":"main.lua","lua_version":"5.5",)"
        R"("engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":true,)"
        R"("required":{}},"authorized_principals":["local","mallory"]})");
    write(child / "main.lua", R"lua(
local wf = require("centurion.workflow")
local request = json.decode(workflow.input())
if request.activity_id == nil then return wf.run_child(2) end
local body, error_json = workflow.try_activity("call", "centurion.take@1", json.encode({ activity_id = request.activity_id }),
  { retry = { max_attempts = 1 } })
if body == nil then
  return workflow.fail(json.encode({ code = "take_failed", message = tostring(error_json), retryable = false }))
end
return workflow.complete(body)
)lua");
    auto const flow = _root / "take-flow";
    write(
        flow / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":["take-child@1"],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"take-flow","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
            R"("required":{{}}}},"authorized_principals":["local","mallory"],"needs":[{}]}})",
            grants));
    write(flow / "main.lua", R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local function request(prompt)
  return { vendor = "claude", prompt = prompt, model = "haiku", effort = "low", deadline_ms = 60000, max_budget_usd = 0.5,
           tools = { "Read", "Edit", "Write" } }
end

local _, kept = wf.agent("Edit the notes. edit-files", { vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.5,
  deadline_ms = 60000, tools = { "Read", "Edit", "Write" }, isolation = "worktree" })
local id = string.sub(kept.workspace.ref, #"refs/centurion/calls/" + 1)
workflow.children("writers", {
  workflow = "take-child@1",
  items = { { key = "item-1", input = json.encode({ activity_id = id }) },
            { key = "item-2", input = json.encode(request(input.p2 or "Summarise NOTES.md. ok-text")) } },
  concurrency = 2,
  on_failure = "collect_all",
  grants = { "agent.run", "workspace.take" },
})
wf.agent(input.third or "Summarise src. ok-text", { vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.5,
  deadline_ms = 60000, tools = { "Read", "Edit", "Write" } })
return workflow.complete("{}")
)lua");
    for (auto const& each : {child, flow}) {
      auto const installed = cli({"bundle", "install", each.string()});
      INFO(installed.out_ << installed.err_);
      REQUIRE(installed.code_ == 0);
    }
  }

  /// Installs the bundle `exec-flow`, which needs a world made with `process.exec`: a first agent call makes the root's
  /// worktree, then a group of two items runs the child bundle `exec-child`, whose item is either a shell command that runs in
  /// that worktree (the input's `command`, when set) or an agent call asking `p1`; the second item asks `p2`.
  void install_exec_flow() const {
    auto const child = _root / "exec-child";
    write(
        child / "bundle.json",
        R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"needs":[],"name":"exec-child","version":1,"entry":"main.lua","lua_version":"5.5",)"
        R"("engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":true,)"
        R"("required":{}},"authorized_principals":["local","mallory"]})");
    write(child / "main.lua", R"lua(
local wf = require("centurion.workflow")
local request = json.decode(workflow.input())
if request.command == nil then return wf.run_child(2) end
local body, error_json = workflow.try_activity("call", "centurion.check@1",
  json.encode({ argv = { "/bin/sh", "-c", request.command }, name = "writer" }), { retry = { max_attempts = 1 } })
if body == nil then
  return workflow.fail(json.encode({ code = "command_failed", message = tostring(error_json), retryable = false }))
end
return workflow.complete(body)
)lua");
    auto const flow = _root / "exec-flow";
    write(
        flow / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":["exec-child@1"],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"exec-flow","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
            R"("required":{{}}}},"authorized_principals":["local","mallory"],"needs":[)"
            R"({{"capability":"agent.run","limits":{{"repository":"{}","vendors":["claude"],)"
            R"("models":{{"claude":["haiku"]}},"efforts":{{"claude":["low"]}},"tools":["Read","Edit","Write"],)"
            R"("max_budget_usd":1,"max_deadline_ms":120000}}}},)"
            R"({{"capability":"process.exec","limits":{{"worktree":{{"root_run":true,"repository":"{}"}},)"
            R"("programs":["/bin/sh"],"max_deadline_ms":60000,"max_output_bytes":65536}}}}]}})",
            repository().string(), repository().string()));
    write(flow / "main.lua", R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())

local function request(prompt)
  return { vendor = "claude", prompt = prompt, model = "haiku", effort = "low", deadline_ms = 60000, max_budget_usd = 0.5,
           tools = { "Read", "Edit", "Write" } }
end

-- The root's worktree is made by its first agent call, which a command needs.
wf.agent("Summarise README.md. ok-text", { vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.5,
  deadline_ms = 60000, tools = { "Read", "Edit", "Write" } })
local first = input.command and { command = input.command } or request(input.p1 or "Summarise README.md. ok-text")
workflow.children("writers", {
  workflow = "exec-child@1",
  items = { { key = "item-1", input = json.encode(first) },
            { key = "item-2", input = json.encode(request(input.p2 or "Summarise NOTES.md. ok-text pause-text")) } },
  concurrency = 2,
  on_failure = "collect_all",
  grants = { "agent.run", "process.exec" },
})
return workflow.complete("{}")
)lua");
    for (auto const& each : {child, flow}) {
      auto const installed = cli({"bundle", "install", each.string()});
      INFO(installed.out_ << installed.err_);
      REQUIRE(installed.code_ == 0);
    }
  }

private:
  /// The library's child bundles, which a parallel group runs once per item: version 2's, and version 3's for the items that
  /// run in a worktree of their own.
  void install_child() const {
    for (auto const* library : {"agent-call", "agent-call-v3"}) {
      auto const child = _root / library;
      fs::create_directories(child);
      for (auto const* file : {"bundle.json", "main.lua"}) {
        fs::copy_file(fs::path{CENTURION_AGENT_CALL} / ".." / library / file, child / file);
      }
      auto const installed = cli({"bundle", "install", child.string()});
      INFO(installed.out_ << installed.err_);
      REQUIRE(installed.code_ == 0);
    }
  }
};

auto run_of(outcome const& ran) -> std::string {
  INFO(ran.out_ << ran.err_);
  return string_at(ran.out_, "/id");
}

/// The log records of the process while it lives: what a record says and its string fields.
class captured_logs {
public:
  struct entry {
    std::string                        message_;
    std::map<std::string, std::string> fields_;
  };

  captured_logs() {
    engine::log::set_sink([this](engine::log::record const& each) {
      auto made = entry{.message_ = std::string{each.message_}, .fields_ = {}};
      for (auto const& field : each.fields_) {
        if (auto const* text = std::get_if<std::string_view>(&field.value_); text != nullptr && !field.local_only_) {
          made.fields_[std::string{field.key_}] = std::string{*text};
        }
      }
      auto const lock = std::scoped_lock{_mutex};
      _entries.push_back(std::move(made));
    });
  }
  captured_logs(captured_logs const&)                    = delete;
  auto operator=(captured_logs const&) -> captured_logs& = delete;
  ~captured_logs() {
    engine::log::set_sink({});
  }

  [[nodiscard]] auto entries() -> std::vector<entry> {
    auto const lock = std::scoped_lock{_mutex};
    return _entries;
  }

private:
  std::mutex         _mutex;
  std::vector<entry> _entries;
};

/// A statement that makes SQLite refuse every insert into @p table with a message that holds planted text.
auto refuse_inserts_into(std::string_view table) -> std::string {
  return std::format("create trigger refuse_{0} before insert on {0} begin select raise(abort, 'PLANTED-statement-9b1c'); end",
                     table);
}

/// Whether @p text is a code: lowercase words joined by underscores.
auto is_code(std::string_view text) -> bool {
  return !text.empty() && text.front() >= 'a' && text.front() <= 'z' && std::ranges::all_of(text, [](char letter) {
    return (letter >= 'a' && letter <= 'z') || (letter >= '0' && letter <= '9') || letter == '_';
  });
}

/// Checks that the logged warnings named @p message carry a code in `reason`, never the failure's message, and returns how
/// many there are.
auto check_logged_reasons(std::vector<captured_logs::entry> const& entries, std::string_view message) -> std::size_t {
  auto count = std::size_t{};
  for (auto const& each : entries) {
    for (auto const& [key, value] : each.fields_) {
      INFO(each.message_ << " " << key << "=" << value);
      CHECK_FALSE(value.contains("PLANTED"));
    }
    if (each.message_ == message) {
      ++count;
      INFO(each.message_ << " error_code=" << each.fields_.at("error_code"));
      CHECK(is_code(each.fields_.at("error_code")));
    }
  }
  return count;
}

} // namespace

TEST_CASE("a resumed run answers the calls that are unchanged and its worktree is as the last of them left it", "[resume]") {
  auto const w       = world{};
  auto const objects = w.repository_state();
  auto const first   = w.start("first", "Summarise src.");
  INFO(first.out_ << first.err_);
  REQUIRE(first.code_ == 0);
  auto const first_run = string_at(first.out_, "/id");
  REQUIRE(string_at(first.out_, "/status") == "completed");
  REQUIRE(w.vendor_calls() == 3);
  REQUIRE(w.call_states(first_run).size() == 3);
  auto const first_states = shell("git -C '" + (w.states() / (first_run + ".git")).string() + "' for-each-ref");
  // Three calls' states and the ref that names the state the worktree was last recorded as.
  CHECK(std::ranges::count(first_states, '\n') == 3);

  SECTION("nothing changed: every call is answered, and no model is called") {
    auto const again = w.start("again", "Summarise src.", {"--resume", first_run});
    INFO(again.out_ << again.err_);
    REQUIRE(again.code_ == 0);
    CHECK(string_at(again.out_, "/status") == "completed");
    for (auto const* answer : {"/result/answers/0/answer", "/result/answers/1/answer", "/result/answers/2/answer"}) {
      CHECK(string_at(again.out_, answer) == string_at(first.out_, answer));
    }
    // A reused call names the resumed run's worktree, not the earlier run's.
    CHECK(string_at(again.out_, "/result/answers/0/workspace/path") == w.worktree(string_at(again.out_, "/id")).string());
    CHECK(w.vendor_calls() == 3);
    auto const rows = w.model_calls(string_at(again.out_, "/id"));
    REQUIRE(rows.size() == 3);
    for (auto const& row : rows) {
      CHECK(row.implementation_ == "reuse");
      CHECK(row.cost_usd_.value_or(0.0) == 0.0);
      CHECK(row.source_run_id_ == std::optional<std::string>{first_run});
      CHECK(row.source_activity_id_.has_value());
    }
    auto const metrics = w.cli({"--json", "run", "metrics", string_at(again.out_, "/id")});
    CHECK(string_at(metrics.out_, "/total/reused_calls") == "3");
    CHECK(string_at(metrics.out_, "/total/calls") == "0");
    CHECK(w.notes(string_at(again.out_, "/id")).empty());
  }

  SECTION("a changed last call runs live from there, in the worktree the second call left") {
    auto const before = shell("git -C '" + (w.states() / (first_run + ".git")).string() + "' for-each-ref");
    auto const again  = w.start("again", "Summarise lib.", {"--resume", first_run});
    INFO(again.out_ << again.err_);
    REQUIRE(again.code_ == 0);
    auto const run = string_at(again.out_, "/id");
    CHECK(string_at(again.out_, "/status") == "completed");
    CHECK(w.vendor_calls() == 4);
    auto const rows = w.model_calls(run);
    REQUIRE(rows.size() == 3);
    CHECK(std::ranges::count_if(rows, [](auto const& row) { return row.implementation_ == "reuse"; }) == 2);
    auto const notes = w.notes(run);
    REQUIRE(notes.size() == 1);
    CHECK(notes.front().kind_ == "miss");
    CHECK(notes.front().reason_ == "input_changed");
    // The first call's edits are in the resumed worktree, which stands at the commit the earlier run's did.
    auto const tree = w.worktree(run);
    CHECK(read(tree / "NEW.txt") != "");
    CHECK(read(tree / "NOTES.md") == read(w.worktree(first_run) / "NOTES.md"));
    CHECK(shell("git -C '" + tree.string() + "' rev-parse HEAD") ==
          shell("git -C '" + w.worktree(first_run).string() + "' rev-parse HEAD"));
    // The earlier run's store is untouched, and the new run's has the state it fetched: it survives the earlier one's removal.
    CHECK(shell("git -C '" + (w.states() / (first_run + ".git")).string() + "' for-each-ref") == before);
    auto const earlier = w.call_states(first_run);
    REQUIRE_FALSE(earlier.empty());
    fs::remove_all(w.states() / (first_run + ".git"));
    auto const kept = w.states() / (run + ".git");
    CHECK(shell("git -C '" + kept.string() + "' cat-file -t " + earlier[1].state_commit_) == "commit");
    CHECK(shell("git -C '" + kept.string() + "' fsck 2>&1 | grep -c -i 'error\\|missing' || true") == "0");
    // The repository gained nothing: no ref of Centurion's in it.
    CHECK(shell("git -C '" + w.repository().string() + "' for-each-ref refs/centurion | wc -l | tr -d ' '") == "0");
    CHECK(w.repository_state() == objects);
  }

  SECTION("a model of the start changes every call, so none is answered, and each says why") {
    auto const again = w.start("again", "Summarise src.", {"--resume", first_run, "--model", "claude=sonnet"});
    INFO(again.out_ << again.err_);
    REQUIRE(again.code_ == 0);
    auto const run = string_at(again.out_, "/id");
    CHECK(w.vendor_calls() == 6);
    auto const rows = w.model_calls(run);
    REQUIRE(rows.size() == 3);
    CHECK(std::ranges::all_of(rows, [](auto const& row) { return row.implementation_ == "real"; }));
    // The script asks for haiku; the three new calls were made with the start's model.
    CHECK(std::ranges::count(shell("cat '" + w.log().string() + "'") | std::views::split('\n') |
                                 std::views::transform([](auto part) { return std::string{part.begin(), part.end()}; }),
                             std::string{"arg=sonnet"}) == 3);
    auto notes = w.notes(run);
    REQUIRE(notes.size() == 3);
    CHECK(std::ranges::count_if(notes, [](auto const& note) { return note.reason_ == "input_changed"; }) == 1);
    CHECK(std::ranges::count_if(notes, [](auto const& note) { return note.reason_ == "after_earlier_miss"; }) == 2);
  }

  SECTION("a run that is not there answers nothing, and says so") {
    auto const again = w.start("again", "Summarise src.", {"--resume", "no-such-run"});
    INFO(again.out_ << again.err_);
    REQUIRE(again.code_ == 0);
    CHECK(w.vendor_calls() == 6);
    auto const notes = w.notes(string_at(again.out_, "/id"));
    REQUIRE_FALSE(notes.empty());
    CHECK(notes.front().reason_ == "source_not_found");
  }

  SECTION("a base commit the repository no longer has is not reused") {
    auto const tree = w.worktree(first_run);
    shell("git -C '" + w.repository().string() + "' worktree remove --force '" + tree.string() + "'");
    shell("git -C '" + w.repository().string() + "' -c user.name=t -c user.email=t@example.invalid commit -q --amend -m other");
    shell("git -C '" + w.repository().string() + "' reflog expire --expire=now --all");
    shell("git -C '" + w.repository().string() + "' gc -q --prune=now");
    auto const again = w.start("again", "Summarise src.", {"--resume", first_run});
    INFO(again.out_ << again.err_);
    REQUIRE(again.code_ == 0);
    auto const notes = w.notes(string_at(again.out_, "/id"));
    REQUIRE_FALSE(notes.empty());
    CHECK(notes.front().reason_ == "resume_base_missing");
    CHECK(w.vendor_calls() >= 4);
  }
}

TEST_CASE("a resumed run can itself be resumed, and reuses what the first resume reused", "[resume]") {
  auto const w      = world{};
  auto const first  = run_of(w.start("first", "Summarise src."));
  auto const second = w.start("second", "Summarise lib.", {"--resume", first});
  REQUIRE(string_at(second.out_, "/status") == "completed");
  auto const second_run = run_of(second);
  REQUIRE(w.vendor_calls() == 4);
  REQUIRE(w.reused(second_run) == 2);
  // The reused calls left a state for the resumed run too: its own store names them.
  CHECK(w.call_states(second_run).size() == 3);

  auto const third = w.start("third", "Summarise doc.", {"--resume", second_run});
  INFO(third.out_ << third.err_);
  REQUIRE(string_at(third.out_, "/status") == "completed");
  auto const third_run = run_of(third);
  // Calls 1 and 2 are answered again from the run that was itself resumed; only the changed call 3 is made.
  CHECK(w.vendor_calls() == 5);
  CHECK(w.reused(third_run) == 2);
  CHECK(w.misses(third_run) == std::vector<std::string>{"input_changed"});
  auto const tree = w.worktree(third_run);
  CHECK(read(tree / "NEW.txt") == "a new file\n");
  CHECK(read(tree / "NOTES.md") == "notes\nThe agent added this line.\n");
}

TEST_CASE("a run that continues in another process still ends its prefix at the first miss", "[resume]") {
  auto w     = world{};
  auto first = run_of(w.start_input("first", R"({"mode":"gated"})"));
  REQUIRE(w.finish(first) == "completed");
  REQUIRE(w.vendor_calls() == 3);

  // Call 1's question changes, so it runs live; the run then waits at its gate.
  auto const held =
      w.start_input("second", R"({"mode":"gated","first":"Edit the notes again. edit-files"})", {"--resume", first});
  REQUIRE(string_at(held.out_, "/status") == "waiting_user");
  auto const second = run_of(held);
  REQUIRE(w.vendor_calls() == 4);

  // The process that held the run is gone. The one that continues it has decided nothing: calls 2 and 3 are unchanged, and
  // still run, because call 1 ended the prefix.
  w.restart();
  REQUIRE(w.finish(second) == "completed");
  CHECK(w.vendor_calls() == 6);
  CHECK(w.reused(second) == 0);
  CHECK(w.misses(second) == std::vector<std::string>{"input_changed", "after_earlier_miss", "after_earlier_miss"});
}

TEST_CASE("a call made again at the place of a miss keeps the first miss on record, also for the process that continues",
          "[resume]") {
  auto w     = world{};
  auto first = run_of(w.start("first", "Summarise src."));
  REQUIRE(w.vendor_calls() == 3);
  // Call 1 changed: it is the first miss, and calls 2 and 3 run live after it.
  auto const second = run_of(w.start_input("second", R"({"first":"Edit the notes again. edit-files"})", {"--resume", first}));
  REQUIRE(w.vendor_calls() == 6);
  REQUIRE(w.reused(second) == 0);

  // The call that missed is made again, as when the process ended while it ran. Another process then continues the run: the
  // unchanged call 3 must still run live, because call 1 ended the prefix.
  auto const again = w.call_again(second, "Edit the notes again");
  INFO((again ? "" : again.error().message_));
  REQUIRE(again.has_value());
  INFO(json::minify(again->value_.root()).value_or(""));
  REQUIRE(w.vendor_calls() == 7);
  w.restart();
  auto const last = w.call_again(second, "Summarise src.");
  REQUIRE(last.has_value());
  CHECK(w.vendor_calls() == 8);
}

TEST_CASE("a miss that records no place, or one that cannot be read, ends reuse for the process that continues", "[resume]") {
  auto       w      = world{};
  auto       first  = run_of(w.start("first", "Summarise src."));
  auto const second = run_of(w.start("second", "Summarise src.", {"--resume", first}));
  REQUIRE(w.vendor_calls() == 3);
  REQUIRE(w.reused(second) == 3);
  // A miss whose place could not be read is written with an empty place: nothing is exempt from it.
  {
    auto writer = centurion::store::open_writer(centurion::store::environment_location(w.database()).value(),
                                                centurion::store::identity_of(w.database()));
    REQUIRE(writer.has_value());
    auto const calls = w.model_calls(second);
    REQUIRE_FALSE(calls.empty());
    REQUIRE(centurion::store::put_resume_note(*writer, {.root_run_id_ = second,
                                                        .run_id_      = calls.front().caller_run_id_,
                                                        .activity_id_ = calls.front().activity_id_,
                                                        .kind_        = "miss",
                                                        .reason_      = "source_unreadable",
                                                        .detail_      = "the place could not be read",
                                                        .position_    = "[]"})
                .has_value());
  }
  w.restart();
  auto const again = w.call_again(second, "Summarise src.");
  REQUIRE(again.has_value());
  CHECK(w.vendor_calls() == 4);
}

TEST_CASE("a process that continues the run never sets the worktree to an older state than one already set", "[resume]") {
  auto w = world{};
  // The writer is the last call: its state is recorded after the two before it, which do not hold its file.
  constexpr auto input = R"({"first":"Summarise lib. ok-text","third":"Edit the notes. edit-files","changes":true})";
  auto const     first = run_of(w.start_input("first", input));
  REQUIRE(w.vendor_calls() == 3);
  auto const second = run_of(w.start_input("second", input, {"--resume", first}));
  REQUIRE(w.vendor_calls() == 3);
  REQUIRE(w.reused(second) == 3);
  REQUIRE(read(w.worktree(second) / "NEW.txt") == "a new file\n");
  // Another process answers the first call, whose state the earlier run recorded before the writer's: the worktree stays as it
  // is.
  w.restart();
  auto const again = w.call_again(second, "Summarise lib");
  REQUIRE(again.has_value());
  CHECK(w.vendor_calls() == 3);
  CHECK(read(w.worktree(second) / "NEW.txt") == "a new file\n");
}

TEST_CASE("a call the earlier run made and this run never reaches does not let a later call be reused", "[resume]") {
  auto const w     = world{};
  auto const first = run_of(w.start_input("first", "{}"));
  REQUIRE(w.vendor_calls() == 3);
  // The first call, which edits the files, is replaced by a call of another kind: the second and third keep their keys and
  // their questions, but the state they stand on holds edits that this run never made.
  auto const again = w.start_input("again", R"({"skip_first":true})", {"--resume", first});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(w.reused(run) == 0);
  CHECK(w.vendor_calls() == 5);
  CHECK(w.misses(run) == std::vector<std::string>{"earlier_call_skipped", "after_earlier_miss"});
  CHECK_FALSE(fs::exists(w.worktree(run) / "NEW.txt"));
}

TEST_CASE("a run that continues in another process finds the worktree as its last reused call left it", "[resume]") {
  auto w     = world{};
  auto first = run_of(w.start_input("first", R"({"mode":"gated"})"));
  REQUIRE(w.finish(first) == "completed");

  // Call 1 is answered, then the run waits at its gate; call 2's question changed, so it runs live after the other process
  // has taken over.
  auto const held = w.start_input("second", R"({"mode":"gated","second":"Summarise lib. ok-text"})", {"--resume", first});
  REQUIRE(string_at(held.out_, "/status") == "waiting_user");
  auto const second = run_of(held);
  REQUIRE(w.vendor_calls() == 3);
  w.restart();
  REQUIRE(w.finish(second) == "completed");
  CHECK(w.vendor_calls() == 5);
  CHECK(w.reused(second) == 1);
  auto const tree = w.worktree(second);
  CHECK(read(tree / "NEW.txt") == "a new file\n");
  CHECK(read(tree / "NOTES.md") == "notes\nThe agent added this line.\n");
}

TEST_CASE("the worktree is as the last reused call left it before anything reads it", "[resume]") {
  auto const w = world{};

  SECTION("a run whose calls are all reused reads the earlier run's changes") {
    auto const first = w.start_input("first", R"({"changes":true})");
    REQUIRE(string_at(first.out_, "/status") == "completed");
    auto const diff = string_at(first.out_, "/result/changes/diff");
    REQUIRE(diff.contains("+a new file"));
    REQUIRE(diff.contains("+The agent added this line."));
    auto const again = w.start_input("again", R"({"changes":true})", {"--resume", run_of(first)});
    INFO(again.out_ << again.err_);
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.vendor_calls() == 3);
    CHECK(w.reused(run_of(again)) == 3);
    CHECK(string_at(again.out_, "/result/changes/diff") == diff);
  }

  SECTION("a chain whose last call writes keeps its file each time the earlier run is resumed") {
    auto const first = w.start_input("first", R"({"first":"Summarise lib. ok-text","third":"Edit the notes. edit-files"})");
    REQUIRE(string_at(first.out_, "/status") == "completed");
    REQUIRE(w.vendor_calls() == 3);
    for (auto round = 0; round < 3; ++round) {
      auto const again =
          w.start_input(std::format("again-{}", round),
                        R"({"first":"Summarise lib. ok-text","third":"Edit the notes. edit-files","changes":true})",
                        {"--resume", run_of(first)});
      INFO("round " << round << ": " << again.out_ << again.err_);
      REQUIRE(string_at(again.out_, "/status") == "completed");
      auto const run = run_of(again);
      CHECK(w.reused(run) == 3);
      CHECK(string_at(again.out_, "/result/changes/diff").contains("+a new file"));
      CHECK(read(w.worktree(run) / "NEW.txt") == "a new file\n");
    }
  }
}

/// Resumes a chain's earlier run, whose states' recorded times @p time_of rewrites, and checks that the worktree keeps the
/// writer's file when a call before the writer is answered again afterwards. The plain calls come before the writer, so their
/// states do not hold its file: a resume that sets one of them after the writer's removes it. Only the order in which the earlier
/// run recorded its states can tell which is the later.
template <typename Function> void resume_chain_with_times(Function&& time_of) {
  constexpr auto input = R"({"first":"Summarise lib. ok-text","third":"Edit the notes. edit-files","changes":true})";
  auto           w     = world{};
  auto const     first = w.start_input("first", input);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  auto const earlier = run_of(first);
  auto const states  = w.call_states(earlier);
  REQUIRE(states.size() == 3);
  REQUIRE(std::ranges::any_of(states, [](auto const& row) { return !world::holds_new_file(row); }));
  REQUIRE(std::ranges::any_of(states, [](auto const& row) { return world::holds_new_file(row); }));
  w.rewrite_recorded_times(earlier, time_of);
  auto const again = w.start_input("again", input, {"--resume", earlier});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(w.reused(run) == 3);
  CHECK(read(w.worktree(run) / "NEW.txt") == "a new file\n");
  // Another process answers the first call again: the worktree keeps the writer's file whatever the times say.
  w.restart();
  REQUIRE(w.call_again(run, "Summarise lib").has_value());
  CHECK(read(w.worktree(run) / "NEW.txt") == "a new file\n");
}

TEST_CASE("reused calls whose earlier states were recorded in the same millisecond leave the later state", "[resume]") {
  resume_chain_with_times([](auto const&) { return 1000; });
}

TEST_CASE("reused calls leave the later state of the earlier run when its times name the wrong order", "[resume]") {
  resume_chain_with_times([](auto const& row) { return world::holds_new_file(row) ? 1000 : 2000; });
}

TEST_CASE("an edited call ends the prefix, also where a later call is unchanged", "[resume]") {
  auto const w     = world{};
  auto const first = run_of(w.start("first", "Summarise src."));
  auto const again = w.start_input("again", R"({"second":"Summarise NOTES.md. ok-text"})", {"--resume", first});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(w.reused(run) == 1);
  // Call 3 asks what it asked before, and is made again.
  CHECK(w.vendor_calls() == 5);
  CHECK(w.misses(run) == std::vector<std::string>{"input_changed", "after_earlier_miss"});
  // `run metrics` says why, call by call, in text and as JSON.
  auto const text = w.cli({"run", "metrics", run});
  CHECK(text.out_.contains("Resume notes"));
  CHECK(text.out_.contains("miss input_changed"));
  CHECK(text.out_.contains("miss after_earlier_miss"));
  auto const shown = w.cli({"--json", "run", "metrics", run});
  CHECK(string_at(shown.out_, "/resume_notes/0/kind") == "miss");
  CHECK(string_at(shown.out_, "/resume_notes/0/reason") == "input_changed");
  CHECK(json::document::parse(shown.out_)->root().at_pointer("/resume_notes")->get_array()->size() == 2);
}

TEST_CASE("a call's budget and deadline alone do not change it, its model, schema and tools do", "[resume]") {
  auto const w = world{};

  SECTION("a changed budget or deadline is still reused") {
    auto const first = run_of(w.start_input("first", R"({"budget":0.5,"deadline":60000})"));
    auto const again = w.start_input("again", R"({"budget":0.25,"deadline":50000})", {"--resume", first});
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.reused(run_of(again)) == 3);
    CHECK(w.vendor_calls() == 3);
    CHECK(w.notes(run_of(again)).empty());
  }
  SECTION("a changed model is a miss") {
    auto const first = run_of(w.start_input("first", "{}"));
    auto const again = w.start_input("again", R"({"model":"sonnet"})", {"--resume", first});
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.reused(run_of(again)) == 0);
    CHECK(w.misses(run_of(again)).front() == "input_changed");
  }
  SECTION("a changed tool set is a miss") {
    auto const first = run_of(w.start_input("first", "{}"));
    auto const again = w.start_input("again", R"({"tools":"read"})", {"--resume", first});
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.reused(run_of(again)) == 0);
    CHECK(w.misses(run_of(again)).front() == "input_changed");
  }
  SECTION("a changed schema is a miss for the call that has it") {
    auto const first = run_of(w.start_input("first", R"({"schema":"colour"})"));
    auto const again = w.start_input("again", R"({"schema":"shade"})", {"--resume", first});
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.reused(run_of(again)) == 2);
    CHECK(w.misses(run_of(again)) == std::vector<std::string>{"input_changed"});
  }
}

TEST_CASE("in a parallel group of shared-worktree calls no item is reused, and the calls after the group run live", "[resume]") {
  auto const w     = world{};
  auto const first = run_of(w.start_input("first", R"({"mode":"parallel"})"));
  REQUIRE(w.vendor_calls() == 4);
  // Item 2 changed. Items 1 and 3 are unchanged, but each left a worktree state beside the states of its siblings, and which of
  // the siblings this run reaches cannot be known when an item is answered.
  auto const again = w.start_input("again", R"({"mode":"parallel","p2":"Summarise doc. ok-text"})", {"--resume", first});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(w.reused(run) == 0);
  CHECK(w.vendor_calls() == 8);
  auto const missed = w.misses(run);
  CHECK(std::ranges::count(missed, "group_sibling_state") == 2);
  CHECK(std::ranges::count(missed, "input_changed") == 1);
  CHECK(std::ranges::count(missed, "after_earlier_miss") == 1);
  CHECK(missed.size() == 4);
}

TEST_CASE("a shared-worktree item whose sibling in the earlier group is not made again is not reused", "[resume]") {
  auto const w = world{};
  // The writer is item 1 and ends at once; item 2 waits, so its state holds the writer's file. The third item reads only.
  constexpr auto input = R"({"mode":"parallel","p1":"Edit the notes. edit-files","p2":"Summarise NOTES.md. ok-text pause-text",)"
                         R"("p3":"Summarise src. ok-text","changes":true})";
  auto const     first = w.start_input("first", input);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  REQUIRE(w.vendor_calls() == 4);
  // Item 2 ends after the writer: the state it was left in holds the writer's file, not only the writer's own state.
  auto const left = w.state_of(run_of(first), "pause-text");
  REQUIRE(left.has_value());
  REQUIRE(world::holds_new_file(*left));

  // This run's item 1 no longer writes. Item 2 is unchanged, but the state it was left in holds item 1's edits, which this run
  // never makes: it must run live, and the worktree must not hold the file.
  auto const again =
      w.start_input("again",
                    R"({"mode":"parallel","p1":"Summarise README.md. ok-text",)"
                    R"("p2":"Summarise NOTES.md. ok-text pause-text","p3":"Summarise src. ok-text","changes":true})",
                    {"--resume", run_of(first)});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(w.reused(run) == 0);
  CHECK(std::ranges::count(w.misses(run), "group_sibling_state") >= 1);
  CHECK_FALSE(fs::exists(w.worktree(run) / "NEW.txt"));
  CHECK_FALSE(string_at(again.out_, "/result/changes/diff").contains("+a new file"));
}

TEST_CASE("a shared-worktree item is not reused when a sibling that failed left no state of its own", "[resume]") {
  auto const w = world{};
  // Item 1 edits a file and fails, and item 3 fails, so neither records a state. Item 2 only reads and ends after them, so its
  // state holds the failed call's file.
  constexpr auto input =
      R"({"mode":"parallel","p1":"Edit the notes. edit-then-error","p2":"Summarise NOTES.md. ok-text pause-text",)"
      R"("p3":"Summarise src. error","changes":true})";
  auto const first = w.start_input("first", input);
  INFO(first.out_ << first.err_);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  auto const first_run = run_of(first);
  REQUIRE_FALSE(w.state_of(first_run, "edit-then-error").has_value());
  auto const left = w.state_of(first_run, "pause-text");
  REQUIRE(left.has_value());
  REQUIRE(world::holds_file(*left, "PARTIAL.txt"));

  // Item 1 no longer edits. Item 2 is unchanged, but the state it was left in holds the failed call's file.
  auto const again = w.start_input("again",
                                   R"({"mode":"parallel","p1":"Summarise README.md. ok-text",)"
                                   R"("p2":"Summarise NOTES.md. ok-text pause-text","p3":"Summarise src. error","changes":true})",
                                   {"--resume", first_run});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(w.reused(run) == 0);
  CHECK(std::ranges::count(w.misses(run), "group_sibling_state") >= 1);
  CHECK_FALSE(fs::exists(w.worktree(run) / "PARTIAL.txt"));
  CHECK(read(w.worktree(run) / "NOTES.md") == "notes\n");
}

TEST_CASE("a shared-worktree item is not reused when a sibling ran a command in the shared worktree", "[resume]") {
  auto const w = world{true};
  // Item 1 is a command that writes a file in the root's worktree. Item 2 only reads and ends after it, so the state it was
  // left in holds the file.
  auto const first = w.start_input("first", R"({"command":"echo partial > PARTIAL.txt"})", {}, "exec-flow");
  INFO(first.out_ << first.err_);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  auto const first_run = run_of(first);
  REQUIRE(fs::exists(w.worktree(first_run) / "PARTIAL.txt"));
  auto const left = w.state_of(first_run, "pause-text");
  REQUIRE(left.has_value());
  REQUIRE(world::holds_file(*left, "PARTIAL.txt"));

  // Item 1 is an agent call that writes nothing. Item 2 is unchanged, but the state it was left in holds the command's file,
  // which this run never writes.
  auto const again = w.start_input("again", "{}", {"--resume", first_run}, "exec-flow");
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(std::ranges::count(w.misses(run), "group_sibling_state") >= 1);
  CHECK_FALSE(fs::exists(w.worktree(run) / "PARTIAL.txt"));
}

TEST_CASE("the items of a parallel group that each run in a worktree of their own are reused as before", "[resume]") {
  auto const w     = world{};
  auto const first = w.start_input("first", R"({"mode":"parallel","isolation":true})");
  INFO(first.out_ << first.err_);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  REQUIRE(w.vendor_calls() == 4);
  auto const again = w.start_input("again", R"({"mode":"parallel","isolation":true,"p2":"Summarise doc. ok-text"})",
                                   {"--resume", run_of(first)});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(w.reused(run) == 2);
  CHECK(w.vendor_calls() == 6);
  CHECK(std::ranges::count(w.misses(run), "group_sibling_state") == 0);
}

TEST_CASE("a resumed run's worktree holds what a reused writer made, not what a failed call began", "[resume]") {
  auto const w      = world{};
  auto const before = w.repository_state();
  // The third call edits a file and a new one, then fails.
  auto const first     = w.start("first", "edit-then-error");
  auto const first_run = run_of(first);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  REQUIRE(fs::exists(w.worktree(first_run) / "PARTIAL.txt"));
  auto const earlier_status = shell("git -C '" + w.worktree(first_run).string() + "' status --porcelain");
  auto const earlier_refs   = shell("git -C '" + w.store_of(first_run).string() + "' for-each-ref");
  // Only the two calls that completed have a state.
  CHECK(w.call_states(first_run).size() == 2);

  auto const again = w.start("again", "Summarise src.", {"--resume", first_run});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run  = run_of(again);
  auto const tree = w.worktree(run);
  CHECK(w.reused(run) == 2);
  CHECK(read(tree / "NEW.txt") == "a new file\n");
  CHECK_FALSE(fs::exists(tree / "PARTIAL.txt"));
  CHECK(read(tree / "NOTES.md") == "notes\nThe agent added this line.\n");
  CHECK(shell("git -C '" + tree.string() + "' rev-parse HEAD") ==
        shell("git -C '" + w.worktree(first_run).string() + "' rev-parse HEAD"));
  // The earlier run's worktree and store are as they were, and the repository holds nothing of either run's states.
  CHECK(shell("git -C '" + w.worktree(first_run).string() + "' status --porcelain") == earlier_status);
  CHECK(shell("git -C '" + w.store_of(first_run).string() + "' for-each-ref") == earlier_refs);
  CHECK(w.repository_state() == before);
}

TEST_CASE("a run that cannot answer says why, call by call", "[resume]") {
  auto w = world{};

  SECTION("a run of another bundle") {
    auto const first = run_of(w.start_input("first", "{}"));
    w.install_flow("other", 1, R"(["haiku","sonnet"])");
    auto const again = w.start_input("again", "{}", {"--resume", first}, "other");
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.reused(run_of(again)) == 0);
    CHECK(w.vendor_calls() == 6);
    CHECK(w.misses(run_of(again)) == std::vector<std::string>(3, "source_other_bundle"));
  }
  SECTION("a run of another owner") {
    auto const first = run_of(w.start_input("first", "{}"));
    auto const again = w.start_input("again", "{}", {"--resume", first, "--principal", "mallory"});
    INFO(again.out_ << again.err_);
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.reused(run_of(again)) == 0);
    CHECK(w.misses(run_of(again)) == std::vector<std::string>(3, "source_other_owner"));
  }
  SECTION("a run that has not ended") {
    auto const held  = run_of(w.start_input("first", R"({"mode":"gated"})"));
    auto const again = w.start_input("again", "{}", {"--resume", held});
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.reused(run_of(again)) == 0);
    CHECK(w.misses(run_of(again)) == std::vector<std::string>(3, "source_active"));
  }
  SECTION("a run whose calls kept no full payload") {
    auto const first = run_of(w.start_input("first", "{}", {"--effects", R"({"capture":"metadata"})"}));
    auto const again = w.start_input("again", "{}", {"--resume", first});
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(w.reused(run_of(again)) == 0);
    CHECK(w.misses(run_of(again)) ==
          std::vector<std::string>{"source_payload_missing", "after_earlier_miss", "after_earlier_miss"});
  }
}

TEST_CASE("a reused call still has to pass the new bundle's grant", "[resume]") {
  auto const w     = world{};
  auto const first = w.start_input("first", R"({"model":"sonnet"})");
  REQUIRE(string_at(first.out_, "/status") == "completed");
  REQUIRE(w.vendor_calls() == 3);
  // Version 2 of the bundle grants haiku only; the earlier run's calls asked for sonnet.
  w.install_flow("flow", 2, R"(["haiku"])");
  auto const again = w.start_input("again", R"({"model":"sonnet"})", {"--resume", run_of(first)});
  INFO(again.out_ << again.err_);
  CHECK(string_at(again.out_, "/status") == "failed");
  CHECK(again.out_.contains("agent_input_refused"));
  CHECK(w.reused(run_of(again)) == 0);
  // The refused call ends the prefix like any other miss, so a script that goes on past it has nothing answered.
  CHECK(w.misses(run_of(again)) == std::vector<std::string>{"input_refused"});
  CHECK(w.vendor_calls() == 3);
}

TEST_CASE("a call whose grants were not fixed by an installed bundle is refused, not answered from the earlier run", "[resume]") {
  auto const w      = world{};
  auto const first  = run_of(w.start("first", "Summarise src."));
  auto const second = run_of(w.start("second", "Summarise src.", {"--resume", first}));
  REQUIRE(w.reused(second) == 3);
  auto const refused = w.call_again(second, "Summarise src.", st::workflow_origin::generated);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == "agent_admission_refused");
  CHECK(w.vendor_calls() == 3);
}

TEST_CASE("a model chosen at start reaches every call of the tree, the calls of a group's children too", "[resume]") {
  auto const w     = world{};
  auto const first = run_of(w.start_input("first", R"({"mode":"parallel"})"));
  REQUIRE(w.launches_with("haiku") == 4);
  auto const again = w.start_input("again", R"({"mode":"parallel"})", {"--resume", first, "--model", "claude=sonnet"});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  // Three children and the call after the group were made again, each with the start's model; none was reused.
  CHECK(w.launches_with("sonnet") == 4);
  CHECK(w.reused(run_of(again)) == 0);
}

TEST_CASE("a state is recorded without the repository's configuration, and nothing of it is left in the repository", "[resume]") {
  auto const w      = world{};
  auto const marker = w.repository().parent_path() / "filter-ran";
  // A clean filter in the repository's own configuration: it would run if git read that configuration to record a state.
  write(w.repository() / ".gitattributes", "*.txt filter=mark\n");
  auto const git = "git -C '" + w.repository().string() + "' ";
  shell(git + "config filter.mark.clean 'touch " + marker.string() + " && cat'");
  shell(git + "add -A && " + git + "-c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m filter");
  auto const before = w.repository_state();
  auto const first  = run_of(w.start("first", "Summarise src."));
  REQUIRE(w.call_states(first).size() == 3);
  auto const again = run_of(w.start("again", "Summarise lib.", {"--resume", first}));
  CHECK_FALSE(fs::exists(marker));
  CHECK(w.repository_state() == before);
  // Removing every store leaves the repository intact.
  fs::remove_all(w.states());
  CHECK(shell(git + "fsck 2>&1 | grep -c -i 'error\\|missing' || true") == "0");
  static_cast<void>(again);
}

// A store failure's message can hold the store's path or a statement. The resume wrapper's warnings name the failure's code,
// which the engine's log sink exports with the rest of the record.
TEST_CASE("a store failure of the resume wrapper is logged as a code, never its message", "[resume]") {
  auto w = world{};

  SECTION("the store belongs to another engine database, so it cannot be opened to record a resumed call") {
    auto const first = run_of(w.start_input("first", "{}"));
    w.install_flow("other", 1, R"(["haiku","sonnet"])");
    w.restart_naming("/PLANTED-path-4d2e91/engine.db");
    auto       logs  = captured_logs{};
    auto const again = w.start_input("again", "{}", {"--resume", first}, "other");
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(check_logged_reasons(logs.entries(), "the store could not be opened to record a resumed call") >= 1);
  }
  SECTION("a note could not be recorded") {
    auto const first = run_of(w.start_input("first", "{}"));
    w.install_flow("other", 1, R"(["haiku","sonnet"])");
    w.execute_on_store(refuse_inserts_into("resume_notes"));
    auto       logs  = captured_logs{};
    auto const again = w.start_input("again", "{}", {"--resume", first}, "other");
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(check_logged_reasons(logs.entries(), "a resume note could not be recorded") >= 1);
  }
  SECTION("a reused call and its state could not be recorded") {
    auto const first = run_of(w.start_input("first", "{}"));
    w.execute_on_store(refuse_inserts_into("model_calls"));
    w.execute_on_store(refuse_inserts_into("call_states"));
    auto       logs  = captured_logs{};
    auto const again = w.start_input("again", "{}", {"--resume", first});
    REQUIRE(string_at(again.out_, "/status") == "completed");
    CHECK(check_logged_reasons(logs.entries(), "a reused call could not be recorded") >= 1);
    CHECK(check_logged_reasons(logs.entries(), "the state of a reused call could not be recorded") >= 1);
  }
  SECTION("the state of a live call could not be recorded") {
    w.execute_on_store(refuse_inserts_into("call_states"));
    auto       logs  = captured_logs{};
    auto const first = w.start_input("first", "{}");
    REQUIRE(string_at(first.out_, "/status") == "completed");
    CHECK(check_logged_reasons(logs.entries(), "worktree state not recorded") >= 1);
  }
}

namespace {

/// The state row the take of @p root recorded, as the run named @p source answered: the one with that source.
auto take_state_answering(std::vector<centurion::store::call_state_row> const& rows, std::string const& source)
    -> std::optional<centurion::store::call_state_row> {
  for (auto const& row : rows) {
    if (row.source_run_id_ == std::optional<std::string>{source}) {
      return row;
    }
  }
  return std::nullopt;
}

} // namespace

TEST_CASE("wf.take sends the id of the kept call and nothing else, and sends nothing for work that was not kept",
          "[resume][take]") {
  auto const w = world{};

  SECTION("a call that kept its work") {
    auto const first = w.start_input("first", R"({"isolate_first":true,"take":true})");
    INFO(first.out_ << first.err_);
    REQUIRE(string_at(first.out_, "/status") == "completed");
    auto const run = run_of(first);
    CHECK(string_at(first.out_, "/result/taken/outcome") == "taken");
    CHECK(string_at(first.out_, "/result/taken/files") == "2");
    auto const ref   = string_at(first.out_, "/result/answers/0/workspace/ref");
    auto const calls = w.effect_calls(run, "workspace.take");
    REQUIRE(calls.size() == 1);
    REQUIRE(calls.front().input_json_);
    CHECK(*calls.front().input_json_ ==
          R"({"activity_id":")" + ref.substr(std::string_view{"refs/centurion/calls/"}.size()) + R"("})");
    CHECK(read(w.worktree(run) / "NEW.txt") == "a new file\n");
    CHECK(read(w.worktree(run) / "NOTES.md") == "notes\nThe agent added this line.\n");
    // The take is one state of the run's worktree, with the call's own name, and the repository gained nothing.
    auto const states = w.call_states(run);
    REQUIRE_FALSE(states.empty());
    CHECK(states.front().activity_id_ == calls.front().activity_id_);
    CHECK(states.front().state_commit_ == string_at(first.out_, "/result/taken/state_commit"));
    CHECK_FALSE(states.front().source_run_id_.has_value());
    CHECK(shell("git -C '" + w.repository().string() + "' for-each-ref refs/centurion | wc -l | tr -d ' '") == "0");
  }

  SECTION("a call that kept nothing") {
    auto const first = w.start_input("first", R"({"isolate_first":true,"take":true,"first":"Summarise README.md. ok-text"})");
    INFO(first.out_ << first.err_);
    REQUIRE(string_at(first.out_, "/status") == "completed");
    CHECK(string_at(first.out_, "/result/taken/outcome") == "nothing_kept");
    CHECK(w.effect_calls(run_of(first), "workspace.take").empty());
  }

  SECTION("a call that was not isolated") {
    auto const first = w.start_input("first", R"({"take":true})");
    INFO(first.out_ << first.err_);
    REQUIRE(string_at(first.out_, "/status") == "completed");
    CHECK(string_at(first.out_, "/result/taken/outcome") == "nothing_kept");
    CHECK(w.effect_calls(run_of(first), "workspace.take").empty());
  }
}

TEST_CASE("a take is answered from the earlier run with the call whose work it took, and the worktree holds that work",
          "[resume][take]") {
  auto const w = world{};
  // The second call fails, so the run that resumes it has the first call and the take to answer, and the rest to run.
  constexpr auto first_input = R"({"isolate_first":true,"take":true,"second":"Summarise README.md. error"})";
  auto const     first       = w.start_input("first", first_input);
  INFO(first.out_ << first.err_);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  auto const first_run = run_of(first);
  REQUIRE(w.vendor_calls() == 3);
  auto const take = w.effect_calls(first_run, "workspace.take");
  REQUIRE(take.size() == 1);

  auto const again = w.start_input("again", R"({"isolate_first":true,"take":true,"second":"Summarise README.md. ok-text"})",
                                   {"--resume", first_run});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  // The first call and the take were answered, and the two after them were made.
  CHECK(w.vendor_calls() == 5);
  CHECK(w.reused(run) == 1);
  CHECK(w.misses(run).front() == "source_not_completed");
  CHECK(string_at(again.out_, "/result/taken/outcome") == "taken");
  CHECK(string_at(again.out_, "/result/taken/state_commit") == string_at(first.out_, "/result/taken/state_commit"));
  auto const answered = take_state_answering(w.call_states(run), first_run);
  REQUIRE(answered);
  CHECK(answered->source_activity_id_ == std::optional<std::string>{take.front().activity_id_});
  CHECK(answered->state_commit_ == string_at(first.out_, "/result/taken/state_commit"));
  // No take ran: the effect log of the resumed run holds the answered call's result, and the worktree holds the kept work.
  auto const tree = w.worktree(run);
  CHECK(read(tree / "NEW.txt") == "a new file\n");
  CHECK(read(tree / "NOTES.md") == "notes\nThe agent added this line.\n");
  CHECK(shell("git -C '" + w.repository().string() + "' for-each-ref refs/centurion | wc -l | tr -d ' '") == "0");
  // The state is in the resumed run's own store and outlives the earlier run's.
  fs::remove_all(w.store_of(first_run));
  CHECK(shell("git -C '" + w.store_of(run).string() + "' cat-file -t " + answered->state_commit_) == "commit");
}

TEST_CASE("a call after a take that the edited script no longer makes is not answered from the earlier run", "[resume][take]") {
  auto const w     = world{};
  auto const first = run_of(w.start_input("first", R"({"isolate_first":true,"take":true})"));
  REQUIRE(w.vendor_calls() == 3);
  // Another kind of call stands in the take's place, so the calls after it keep their keys; their states hold the take's work.
  auto const again = w.start_input("again", R"({"isolate_first":true,"skip_take":true})", {"--resume", first});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  CHECK(w.reused(run) == 1);
  CHECK(w.vendor_calls() == 5);
  CHECK(w.misses(run) == std::vector<std::string>{"earlier_call_skipped", "after_earlier_miss"});
  CHECK_FALSE(fs::exists(w.worktree(run) / "NEW.txt"));
}

TEST_CASE("a process that continues the run still counts the take it answered as answered", "[resume][take]") {
  auto           w     = world{};
  constexpr auto input = R"({"mode":"gated","isolate_first":true,"take":true})";
  auto const     first = run_of(w.start_input("first", input));
  REQUIRE(w.finish(first) == "completed");
  REQUIRE(w.vendor_calls() == 3);

  // The first call and the take are answered, then the run waits at its gate; another process continues it and answers the two
  // calls after the gate, whose states stand on the take's.
  auto const held = w.start_input("second", input, {"--resume", first});
  REQUIRE(string_at(held.out_, "/status") == "waiting_user");
  auto const second = run_of(held);
  REQUIRE(take_state_answering(w.call_states(second), first));
  w.restart();
  REQUIRE(w.finish(second) == "completed");
  CHECK(w.vendor_calls() == 3);
  CHECK(w.reused(second) == 3);
  CHECK(w.misses(second).empty());
  CHECK(read(w.worktree(second) / "NEW.txt") == "a new file\n");
}

TEST_CASE("a take in a parallel group blocks the reuse of a shared-worktree item beside it", "[resume][take]") {
  auto const w     = world{};
  auto const first = w.start_input("first", "{}", {}, "take-flow");
  INFO(first.out_ << first.err_);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  auto const first_run = run_of(first);
  REQUIRE(w.vendor_calls() == 3);
  REQUIRE(read(w.worktree(first_run) / "NEW.txt") == "a new file\n");

  auto const again = w.start_input("again", "{}", {"--resume", first_run}, "take-flow");
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  // Only the isolated call is answered: the item that shares the worktree stands beside a take, which may have changed it, and
  // the take beside an item that may have too. Both are made again, and so is the call after the group.
  CHECK(w.reused(run) == 1);
  CHECK(w.vendor_calls() == 5);
  auto const misses = w.misses(run);
  CHECK(std::ranges::count(misses, "group_sibling_state") >= 1);
  CHECK(read(w.worktree(run) / "NEW.txt") == "a new file\n");
}

TEST_CASE("a take that changed nothing is answered from the earlier run too, and the calls after it keep their answers",
          "[resume][take]") {
  auto const     w     = world{};
  constexpr auto input = R"({"isolate_first":true,"take":true,"take_twice":true,"second":"Summarise README.md. error"})";
  auto const     first = w.start_input("first", input);
  INFO(first.out_ << first.err_);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  auto const first_run = run_of(first);
  REQUIRE(w.vendor_calls() == 3);
  CHECK(string_at(first.out_, "/result/taken/outcome") == "taken");
  CHECK(string_at(first.out_, "/result/again/outcome") == "unchanged");
  auto const takes = w.effect_calls(first_run, "workspace.take");
  REQUIRE(takes.size() == 2);
  // The take that changed nothing left a state of its own, which names the worktree's state.
  auto const states = w.call_states(first_run);
  REQUIRE(states.size() == 3);
  CHECK(states.at(1).activity_id_ == takes.at(1).activity_id_);
  CHECK(states.at(1).state_commit_ == string_at(first.out_, "/result/again/state_commit"));
  CHECK(states.at(1).sequence_ > states.at(0).sequence_);

  auto const again =
      w.start_input("again", R"({"isolate_first":true,"take":true,"take_twice":true,"second":"Summarise README.md. ok-text"})",
                    {"--resume", first_run});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  // Only the call that failed and the one after it were made again: both takes were answered.
  CHECK(w.vendor_calls() == 5);
  CHECK(w.misses(run).front() == "source_not_completed");
  CHECK(string_at(again.out_, "/result/again/outcome") == "unchanged");
  CHECK(string_at(again.out_, "/result/again/state_commit") == string_at(first.out_, "/result/again/state_commit"));
  auto const own = w.call_states(run);
  auto const answered =
      std::ranges::count_if(own, [&](auto const& row) { return row.source_run_id_ == std::optional<std::string>{first_run}; });
  CHECK(answered == 2);
  CHECK(w.effect_calls(run, "workspace.take").size() == 2);
  CHECK(read(w.worktree(run) / "NEW.txt") == "a new file\n");
}

TEST_CASE("a take the earlier run never made runs live in the resumed run, on the kept commit copied from the earlier store",
          "[resume][take]") {
  auto const w     = world{};
  auto const first = w.start_input("first", R"({"isolate_first":true})");
  INFO(first.out_ << first.err_);
  REQUIRE(string_at(first.out_, "/status") == "completed");
  auto const first_run = run_of(first);
  REQUIRE(w.effect_calls(first_run, "workspace.take").empty());
  REQUIRE_FALSE(fs::exists(w.worktree(first_run) / "NEW.txt"));

  auto const again = w.start_input("again", R"({"isolate_first":true,"take":true})", {"--resume", first_run});
  INFO(again.out_ << again.err_);
  REQUIRE(string_at(again.out_, "/status") == "completed");
  auto const run = run_of(again);
  // The isolated call was answered; the take, which the earlier run did not make, ran here and merged the copy.
  CHECK(w.reused(run) >= 1);
  CHECK(w.misses(run).front() == "no_source_call");
  CHECK(string_at(again.out_, "/result/taken/outcome") == "taken");
  auto const calls = w.effect_calls(run, "workspace.take");
  REQUIRE(calls.size() == 1);
  CHECK(read(w.worktree(run) / "NEW.txt") == "a new file\n");
  auto const store = string_at(again.out_, "/result/answers/0/workspace/store");
  REQUIRE_FALSE(store.empty());
  CHECK(store == w.store_of(run).string());
  CHECK(shell("git -C '" + store + "' cat-file -t " + string_at(again.out_, "/result/taken/kept_commit")) == "commit");
  auto const states = w.call_states(run);
  auto const live = std::ranges::find_if(states, [&](auto const& row) { return row.activity_id_ == calls.front().activity_id_; });
  REQUIRE(live != states.end());
  CHECK_FALSE(live->source_run_id_.has_value());
  CHECK(live->state_commit_ == string_at(again.out_, "/result/taken/state_commit"));
}
