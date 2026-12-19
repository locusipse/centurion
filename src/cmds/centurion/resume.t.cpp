// A run started with `delivery start --resume RUN` answers the agent calls of RUN that are unchanged from RUN's recorded results,
// runs every call from the first change on, and finds its worktree as RUN's was after the last call it reused. The runs here
// call the fake claude, so no model is called.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.host;
import centurion.host.agent_run;
import centurion.host.resume;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;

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
  centurion::host::agent_run::options          _agent;

public:
  world() {
    auto pattern = (fs::temp_directory_path() / "centurion-resume-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    write(repository() / "README.md", "Teal is the colour.\n");
    write(repository() / "NOTES.md", "notes\n");
    auto const git = "git -C '" + repository().string() + "' ";
    REQUIRE(std::system(("git init -q -b main '" + repository().string() + "' && " + git + "add -A && " + git +
                         "-c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init")
                            .c_str()) == 0);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    REQUIRE(centurion::host::add_turn_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_agent_activity(*_registry).has_value());
    _agent.claude_         = CENTURION_FAKE_CLAUDE;
    _agent.codex_          = CENTURION_FAKE_CODEX;
    _agent.worktrees_root_ = _root / "state/worktrees";
    _agent.evidence_root_  = _root / "state/evidence";
    _agent.environment_    = {{"FAKE_CLAUDE_LOG", log().string()}, {"FAKE_CODEX_LOG", (_root / "codex.log").string()}};
    _options               = centurion::host::runtime_options(database(), _registry, _agent);
    centurion::host::resume::install(_options, {.engine_database_ = database(),
                                                .store_file_      = centurion::store::environment_location(database()),
                                                .identity_        = centurion::store::identity_of(database()),
                                                .agent_           = _agent});
    install_bundle();
  }
  world(world const&)                    = delete;
  auto operator=(world const&) -> world& = delete;
  ~world() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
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
    return *centurion::host::agent_run::worktree_path(root_run, _agent);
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

  /// Starts the chain with @p third as the question of its last call, and waits for it to end.
  [[nodiscard]] auto start(std::string const& key, std::string const& third, std::vector<std::string> more = {}) const
      -> outcome {
    auto words = std::vector<std::string>{"--json", "delivery",  "start", "chain",   "--input", R"({"third":")" + third + R"("})",
                                          "--wait", "--timeout", "120",   "--local", "--key",   key};
    words.insert(words.end(), more.begin(), more.end());
    return cli(std::move(words));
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
  [[nodiscard]] auto notes(std::string const& root) const -> std::vector<centurion::store::resume_note_row> {
    auto read = reader();
    auto rows = centurion::store::resume_notes(read->connection_, root);
    REQUIRE(rows.has_value());
    return std::move(*rows);
  }
  [[nodiscard]] auto call_states(std::string const& root) const -> std::vector<centurion::store::call_state_row> {
    auto read = reader();
    auto rows = centurion::store::call_states(read->connection_, root);
    REQUIRE(rows.has_value());
    return std::move(*rows);
  }

private:
  /// Three agent calls in a row: the first edits files, the second answers, the third asks the start's question.
  void install_bundle() const {
    auto const bundle = _root / "chain";
    write(
        bundle / "bundle.json",
        std::format(R"({{"schema_version":1,"name":"chain","version":1,"entry":"main.lua","lua_version":"5.5",)"
                    R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
                    R"("required":{{"third":"string"}}}},"authorized_principals":["local"],"grants":[)"
                    R"({{"capability":"agent.run","limits":{{"repository":"{}","vendors":["claude"],)"
                    R"("models":{{"claude":["haiku","sonnet"]}},"efforts":{{"claude":["low"]}},"tools":["Read","Edit","Write"],)"
                    R"("max_budget_usd":1,"max_deadline_ms":120000}}}}]}})",
                    repository().string()));
    write(bundle / "main.lua", R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())
local options = { vendor = "claude", model = "haiku", effort = "low", tools = { "Read", "Edit", "Write" },
                  max_budget_usd = 0.5, deadline_ms = 60000 }
local out = {}
local _, one = wf.agent("Edit the notes. edit-files", options)
out[1] = one
local _, two = wf.agent("Summarise README.md. ok-text", options)
out[2] = two
local _, three = wf.agent(input.third .. " ok-text", options)
out[3] = three
return workflow.complete(json.encode(out))
)lua");
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }
};

} // namespace

TEST_CASE("a resumed run answers the calls that are unchanged and its worktree is as the last of them left it", "[resume]") {
  auto const w     = world{};
  auto const first = w.start("first", "Summarise src.");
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
    CHECK(string_at(again.out_, "/result") == string_at(first.out_, "/result"));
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
