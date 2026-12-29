// The replay backend and `centurion recording export`, through the command tree as the binary composes it. A live
// run against the fake claude (and the fake codex) is exported from its effect log; the same bundle then runs in a replay
// runtime, over a database of its own, whose `claude` and `codex` do not exist: its turns are answered from the recordings, the
// workflow's Lua runs in full, no CLI is started, and its effect rows and `model_calls` rows say `replay`. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.capabilities.anthropic_turn;
import centurion.host.recording;
import centurion.store;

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
namespace rec    = centurion::host::recording;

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

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

auto read(fs::path const& path) -> std::string {
  auto in = std::ifstream{path, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, {}};
}

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  INFO(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto text_at(json::document const& document, std::string_view pointer) -> std::string {
  auto const value = document.root().at_pointer(pointer);
  INFO(pointer);
  REQUIRE(value.has_value());
  if (auto text = value->get<std::string_view>()) {
    return std::string{*text};
  }
  auto minified = json::minify(*value);
  REQUIRE(minified.has_value());
  return *minified;
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Sets an environment variable for one scope and restores what was there.
class scoped_environment {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  scoped_environment(std::string name, std::string const& value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    ::setenv(_name.c_str(), value.c_str(), 1);
  }
  scoped_environment(scoped_environment const&)                    = delete;
  auto operator=(scoped_environment const&) -> scoped_environment& = delete;
  ~scoped_environment() {
    if (_previous) {
      ::setenv(_name.c_str(), _previous->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// A fake Messages API on 127.0.0.1: one scripted event stream per connection, in order. It counts what reaches it,
/// which is how a test shows that a replay makes no connection.
class fake_api {
  int                      _listener{-1};
  int                      _port{};
  std::atomic<std::size_t> _connections{};
  std::jthread             _thread;

public:
  explicit fake_api(std::vector<std::string> responses) {
    _listener               = ::socket(AF_INET, SOCK_STREAM, 0);
    auto address            = sockaddr_in{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(_listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0);
    REQUIRE(::listen(_listener, 4) == 0);
    auto length = socklen_t{sizeof address};
    REQUIRE(::getsockname(_listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    _port   = ntohs(address.sin_port);
    _thread = std::jthread([this, responses = std::move(responses)] {
      for (auto const& response : responses) {
        auto const peer = ::accept(_listener, nullptr, nullptr);
        if (peer < 0) {
          return;
        }
        ++_connections;
        auto request = std::string{};
        auto buffer  = std::array<char, 8192>{};
        auto wanted  = std::string::npos;
        while (wanted == std::string::npos || request.size() < wanted) {
          auto const got = ::read(peer, buffer.data(), buffer.size());
          if (got <= 0) {
            break;
          }
          request.append(buffer.data(), static_cast<std::size_t>(got));
          auto const end = request.find("\r\n\r\n");
          if (wanted == std::string::npos && end != std::string::npos) {
            auto head = request.substr(0, end);
            std::ranges::transform(head, head.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            auto const at = head.find("content-length: ");
            wanted        = end + 4 + (at == std::string::npos ? 0 : std::stoul(head.substr(at + 16)));
          }
        }
        auto const head = std::string{"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"};
        auto const body = head + response;
        (void)::write(peer, body.data(), body.size());
        ::close(peer);
      }
    });
  }
  ~fake_api() {
    ::shutdown(_listener, SHUT_RDWR);
    ::close(_listener);
  }
  fake_api(fake_api const&)                    = delete;
  auto operator=(fake_api const&) -> fake_api& = delete;

  [[nodiscard]] auto base_url() const -> std::string {
    return std::format("http://127.0.0.1:{}", _port);
  }
  /// The connections accepted so far.
  [[nodiscard]] auto connections() const -> std::size_t {
    return _connections.load();
  }
};

/// An event stream from its events' JSON; each event's name is its type.
auto events(std::vector<std::string> const& each) -> std::string {
  auto out = std::string{};
  for (auto const& data : each) {
    auto const parsed = json::document::parse(data);
    REQUIRE(parsed.has_value());
    out += std::format("event: {}\ndata: {}\n\n", *parsed->root().at_key("type")->get<std::string_view>(), data);
  }
  return out;
}

/// One runtime over a database of its own: live, over the fakes, or a replay runtime whose CLIs do not exist.
class side {
  fs::path                                     _directory;
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  side(fs::path directory, fs::path const& repository, fs::path const& log, std::shared_ptr<rec::file const> recordings,
       std::string const& api = {})
      : _directory(std::move(directory)) {
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    REQUIRE(centurion::host::add_turn_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_read_file_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_agent_activity(*_registry).has_value());
    auto settings    = centurion::capabilities::agent_run::options{};
    settings.claude_ = recordings ? "/nonexistent/claude" : CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    settings.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _directory / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    settings.codex_          = recordings ? "/nonexistent/codex" : CENTURION_FAKE_CODEX;
    settings.worktrees_root_ = _directory / "state/worktrees";
    settings.evidence_root_  = _directory / "state/evidence";
    settings.environment_    = {{"FAKE_CLAUDE_LOG", log.string()}, {"FAKE_CODEX_LOG", (_directory / "codex.log").string()}};
    _options =
        recordings
            ? ungated(centurion::host::replay_runtime_options(database(), _registry, std::move(recordings), settings))
            : ungated(centurion::host::runtime_options(database(), _registry, settings, {},
                                                       api.empty() ? centurion::capabilities::anthropic_turn::settings{}
                                                                   : centurion::capabilities::anthropic_turn::settings{
                                                                         .api_key_ = "sk-ant-test-0000", .base_url_ = api}));
    install(repository);
  }

  [[nodiscard]] auto database() const -> fs::path {
    return _directory / "centurion.db";
  }
  [[nodiscard]] auto options() const -> engine::runtime::runtime_options const& {
    return _options;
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

  [[nodiscard]] auto start(std::string_view bundle, std::string_view input, std::string const& key,
                           std::vector<std::string> more = {}) const -> outcome {
    auto words = std::vector<std::string>{"--json", "run",       "start", std::string{bundle}, "--input", std::string{input},
                                          "--wait", "--timeout", "60",    "--local",           "--key",   key};
    words.insert(words.end(), more.begin(), more.end());
    return cli(std::move(words));
  }

private:
  auto install_bundle(fs::path const& bundle, std::string_view manifest, std::string_view main) const -> void {
    write(bundle / "bundle.json", manifest);
    write(bundle / "main.lua", main);
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  auto install(fs::path const& repository) const -> void {
    install_bundle(
        _directory / "tool-loop",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"tool-loop","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
            R"("required":{{"scenario":"string","max_turns":"number"}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"turn.call","limits":{{"vendors":["claude"],"models":{{"claude":["sonnet"]}},)"
            R"("efforts":{{"claude":["low"]}},"max_budget_usd":0.5,"max_deadline_ms":120000}}}},)"
            R"({{"capability":"workspace.read","limits":{{"repository":{}}}}}]}})",
            quote(repository.string())),
        R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())
local result = wf.tool_loop({
  vendor = "claude",
  model = "sonnet",
  effort = "low",
  system = "Answer from the repository's files.",
  messages = { { role = "user", content = { { type = "text", text = "What colour? @turn:" .. input.scenario } } } },
  tools = { wf.tools.read_file },
  response_schema = {
    type = "object", required = json.array({ "answer", "files" }), additionalProperties = false,
    properties = { answer = { type = "string" }, files = { type = "array", items = { type = "string" } } },
  },
  max_budget_usd = 0.4,
  deadline_ms = 60000,
}, { max_turns = input.max_turns })
return workflow.complete(json.encode(result))
)lua");
    install_bundle(
        _directory / "codex-turns",
        R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"name":"codex-turns","version":1,"entry":"main.lua","lua_version":"5.5",)"
        R"("engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":false,"required":{}},)"
        R"("authorized_principals":["local"],"needs":[{"capability":"turn.call","limits":{"vendors":["codex"],)"
        R"("models":{"codex":["gpt-6.2-astra"]},"efforts":{"codex":["low"]},"max_deadline_ms":120000}}]})",
        R"lua(
local wf = require("centurion.workflow")
local outcomes = {}
for index, scenario in ipairs({ "turn-answer", "turn-shell" }) do
  local reply = wf.model({
    vendor = "codex", model = "gpt-6.2-astra", effort = "low", deadline_ms = 60000,
    messages = { { role = "user", content = { { type = "text", text = "Colour? @turn:" .. scenario } } } },
    response_schema = {
      type = "object", required = json.array({ "colour" }), additionalProperties = false,
      properties = { colour = { type = "string" } },
    },
  })
  outcomes[index] = reply.outcome
end
return workflow.complete(json.encode({ outcomes = outcomes }))
)lua");
    install_bundle(
        _directory / "api-loop",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"api-loop","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
            R"("required":{{}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"turn.call","limits":{{"vendors":["anthropic"],"models":{{"anthropic":["claude-opus-5-5"]}},)"
            R"("efforts":{{"anthropic":["low"]}},"max_budget_usd":1,"max_deadline_ms":120000}}}},)"
            R"({{"capability":"workspace.read","limits":{{"repository":{}}}}}]}})",
            quote(repository.string())),
        R"lua(
local wf = require("centurion.workflow")
local result = wf.tool_loop({
  vendor = "anthropic",
  model = "claude-opus-5-5",
  effort = "low",
  system = "Answer from the repository's files.",
  messages = { { role = "user", content = { { type = "text", text = "What colour?" } } } },
  tools = { wf.tools.read_file },
  response_schema = {
    type = "object", required = json.array({ "answer" }), additionalProperties = false,
    properties = { answer = { type = "string" } },
  },
  max_budget_usd = 0.5,
  deadline_ms = 60000,
}, { max_turns = 4 })
return workflow.complete(json.encode(result))
)lua");
    // A workflow that makes an agent call: replay cannot answer it.
    install_bundle(
        _directory / "agent-call",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"agent-call","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
            R"("required":{{}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"agent.run","limits":{{"repository":{},"vendors":["claude"],"models":{{"claude":["haiku"]}},)"
            R"("efforts":{{"claude":["low"]}},"tools":["Read"],"max_budget_usd":0.5,"max_deadline_ms":120000}}}}]}})",
            quote(repository.string())),
        R"lua(
local wf = require("centurion.workflow")
local ok, reply = wf.agent("Summarise README.md. stream-text", {
  vendor = "claude", model = "haiku", effort = "low", tools = { "Read" }, max_budget_usd = 0.5, deadline_ms = 60000,
})
return workflow.complete(json.encode({ ok = ok and true or false }))
)lua");
  }
};

/// A repository, the fake claude's log, and the live side's database.
class space {
  fs::path _root;

public:
  space() {
    auto pattern = (fs::temp_directory_path() / "centurion-replay-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    write(repository() / "README.md", "Teal is the colour.\n");
    write(repository() / "src" / "main.c", "int main(void) { return 0; }\n");
    auto const git = "git -C '" + repository().string() + "' ";
    REQUIRE(std::system(("git init -q -b main '" + repository().string() + "' && " + git + "add -A && " + git +
                         "-c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init")
                            .c_str()) == 0);
  }
  space(space const&)                    = delete;
  auto operator=(space const&) -> space& = delete;
  ~space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto root() const -> fs::path const& {
    return _root;
  }
  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  [[nodiscard]] auto log() const -> fs::path {
    return _root / "fake.log";
  }
  [[nodiscard]] auto live(std::string const& api = {}) const -> std::unique_ptr<side> {
    return std::make_unique<side>(_root / "live", repository(), log(), nullptr, api);
  }
  /// A replay runtime over a database of its own, answering from @p recordings.
  [[nodiscard]] auto replay(std::shared_ptr<rec::file const> recordings) const -> std::unique_ptr<side> {
    return std::make_unique<side>(_root / "replay", repository(), log(), std::move(recordings));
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
  [[nodiscard]] auto codex_home() const -> fs::path {
    write(_root / "codex-home" / "auth.json", R"({"tokens":"x"})");
    return _root / "codex-home";
  }
};

auto stored_calls(fs::path const& database, std::string_view root) -> std::vector<centurion::store::model_call_row> {
  auto opened = centurion::store::open_reader(centurion::store::environment_location(database).value(),
                                              centurion::store::identity_of(database));
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto rows = centurion::store::model_calls((*opened)->connection_, root);
  REQUIRE(rows.has_value());
  return std::move(*rows);
}

/// Exports a finished live run to a recordings file and loads it.
auto export_run(side const& from, std::string_view root, fs::path const& file) -> std::shared_ptr<rec::file const> {
  auto const exported = from.cli({"recording", "export", std::string{root}, "--out", file.string()});
  INFO(exported.out_ << exported.err_);
  REQUIRE(exported.code_ == 0);
  auto loaded = rec::load(file);
  REQUIRE(loaded.has_value());
  return std::make_shared<rec::file const>(std::move(*loaded));
}

} // namespace

TEST_CASE("a live run exports to recordings, and its replay ends with the same result, with no CLI started", "[replay][export]") {
  auto const world = space{};
  auto const live  = world.live();
  auto const ran   = live->start("tool-loop", R"({"scenario":"turn-loop","max_turns":6})", "live");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  REQUIRE(text_at(result, "/status") == "completed");
  auto const root = text_at(result, "/id");
  REQUIRE(world.vendor_calls() == 3);

  // The export: three turns, sorted by key, unique, the same bytes every time, and equal to what standard output gives.
  auto const file     = world.root() / "recordings.jsonl";
  auto const recorded = export_run(*live, root, file);
  CHECK(recorded->entries_.size() == 3);
  CHECK(std::ranges::is_sorted(recorded->entries_, {}, &rec::entry::input_sha256_));
  auto const text = read(file);
  CHECK(text == rec::render(*recorded));
  auto const printed = live->cli({"recording", "export", root});
  CHECK(printed.code_ == 0);
  CHECK(printed.out_ == text);
  CHECK(printed.err_.empty());
  CHECK(std::ranges::count(text, '\n') == 3);

  // The replay: a new run in a runtime of its own, in which the workflow and its Lua run in full.
  auto const replay = world.replay(recorded);
  auto const again  = replay->start("tool-loop", R"({"scenario":"turn-loop","max_turns":6})", "replayed");
  INFO(again.out_ << again.err_);
  REQUIRE(again.code_ == 0);
  auto const replayed = parse(again.out_);
  CHECK(text_at(replayed, "/status") == "completed");
  CHECK(text_at(replayed, "/id") != root);
  CHECK(text_at(replayed, "/result") == text_at(result, "/result"));
  // The tool-use ids chain across the replayed turns: each result's ids are the recorded ones, so the next turn's input, which
  // carries them, is the recorded input and finds its recording. The loop's keys are built from those ids.
  CHECK(text_at(replayed, "/result/tool_calls/0/key") == text_at(result, "/result/tool_calls/0/key"));
  CHECK(text_at(replayed, "/result/tool_calls/2/key") == text_at(result, "/result/tool_calls/2/key"));
  CHECK(text_at(replayed, "/result/messages/1") == text_at(result, "/result/messages/1"));
  CHECK(text_at(replayed, "/result/messages/3") == text_at(result, "/result/messages/3"));
  // The reads ran in the replay too: the results of the file reads are in the conversation.
  CHECK(text_at(replayed, "/result/messages/2/content/0/content/0/value/content") == "Teal is the colour.\n");
  // No CLI was started: the fake's log has the live run's three calls and no more, and the replay's `claude` does not exist.
  CHECK(world.vendor_calls() == 3);

  // The effect log says `replay`, never the real implementation.
  auto const effects = replay->cli({"--json", "run", "effects", text_at(replayed, "/id")});
  REQUIRE(effects.code_ == 0);
  auto const calls = parse(effects.out_);
  auto       turns = std::size_t{};
  for (auto const call : *calls.root().get_array()) {
    if (call.at_key("capability")->get<std::string_view>().value() == "turn.call") {
      ++turns;
      CHECK(call.at_key("implementation")->get<std::string_view>().value() == "replay");
      CHECK(call.at_key("state")->get<std::string_view>().value() == "finished");
    }
  }
  CHECK(turns == 3);
  // The live run's rows said `turn.call/headless@1`.
  CHECK(live->cli({"--json", "run", "effects", root}).out_.contains("turn.call/headless@1"));

  // Each replayed turn is a `model_calls` row with implementation `replay`, keeping the recorded usage and cost; the sums
  // count the calls and add nothing to tokens, cost or latency.
  auto const rows      = stored_calls(replay->database(), text_at(replayed, "/id"));
  auto const live_rows = stored_calls(live->database(), root);
  REQUIRE(rows.size() == 3);
  REQUIRE(live_rows.size() == 3);
  for (auto const& row : rows) {
    CHECK(row.implementation_ == "replay");
    CHECK(row.kind_ == "model");
    CHECK(row.vendor_ == "claude");
  }
  auto const by_activity = [](auto const& a, auto const& b) { return a.output_tokens_ < b.output_tokens_; };
  auto       sorted_rows = rows;
  auto       sorted_live = live_rows;
  std::ranges::sort(sorted_rows, by_activity);
  std::ranges::sort(sorted_live, by_activity);
  for (auto index = std::size_t{}; index < 3; ++index) {
    CHECK(sorted_rows[index].input_tokens_ == sorted_live[index].input_tokens_);
    CHECK(sorted_rows[index].output_tokens_ == sorted_live[index].output_tokens_);
    CHECK(sorted_rows[index].cost_usd_ == sorted_live[index].cost_usd_);
    CHECK(sorted_rows[index].model_ == sorted_live[index].model_);
  }
  auto const metrics = parse(replay->cli({"--json", "run", "metrics", text_at(replayed, "/id")}).out_);
  CHECK(text_at(metrics, "/total/calls") == "0");
  CHECK(text_at(metrics, "/total/replayed_calls") == "3");
  CHECK(text_at(metrics, "/total/cost_usd") == "0");
  CHECK(text_at(metrics, "/total/tokens/input") == "null");
  // The live side's rows are all real.
  CHECK(std::ranges::all_of(live_rows, [](auto const& row) { return row.implementation_ == "real"; }));
  // Exporting the replay gives the same file: the recordings are stable.
  CHECK(replay->cli({"recording", "export", text_at(replayed, "/id")}).out_ == text);
}

TEST_CASE("a turn whose input has no recording fails not_recorded, and nothing is called or written", "[replay]") {
  auto const world = space{};
  auto const live  = world.live();
  auto const ran   = live->start("tool-loop", R"({"scenario":"turn-loop","max_turns":6})", "live");
  REQUIRE(ran.code_ == 0);
  auto const recorded = export_run(*live, text_at(parse(ran.out_), "/id"), world.root() / "recordings.jsonl");
  auto const replay   = world.replay(recorded);
  // Another question: the first turn's input is not in the file.
  auto const missed = replay->start("tool-loop", R"({"scenario":"turn-answer","max_turns":6})", "miss");
  INFO(missed.out_ << missed.err_);
  auto const run = parse(missed.out_);
  CHECK(text_at(run, "/status") == "failed");
  CHECK(missed.out_.contains("not_recorded"));
  CHECK(world.vendor_calls() == 3);
  // No call was made, so no row was written: the replay's store may not even exist.
  auto const store  = centurion::store::environment_location(replay->database()).value();
  auto       opened = centurion::store::open_reader(store, centurion::store::identity_of(replay->database()));
  REQUIRE(opened.has_value());
  CHECK((!*opened || centurion::store::model_calls((**opened).connection_, text_at(run, "/id")).value().empty()));
}

TEST_CASE("Codex turns replay too, with the vendor action they recorded", "[replay][export]") {
  auto const world = space{};
  auto const home  = scoped_environment{"CODEX_HOME", world.codex_home().string()};
  auto const live  = world.live();
  auto const ran   = live->start("codex-turns", "{}", "codex");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  REQUIRE(text_at(result, "/result") == R"({"outcomes":["completed","vendor_action_used"]})");
  auto const recorded = export_run(*live, text_at(result, "/id"), world.root() / "codex.jsonl");
  REQUIRE(recorded->entries_.size() == 2);
  // A replay runtime has no Codex login: the environment names no home.
  auto const without = scoped_environment{"CODEX_HOME", (world.root() / "no-codex-home").string()};
  auto const replay  = world.replay(recorded);
  auto const again   = replay->start("codex-turns", "{}", "codex-replayed");
  INFO(again.out_ << again.err_);
  REQUIRE(again.code_ == 0);
  CHECK(text_at(parse(again.out_), "/result") == R"({"outcomes":["completed","vendor_action_used"]})");
  auto const rows = stored_calls(replay->database(), text_at(parse(again.out_), "/id"));
  REQUIRE(rows.size() == 2);
  CHECK(std::ranges::all_of(rows, [](auto const& row) { return row.implementation_ == "replay" && row.vendor_ == "codex"; }));
}

TEST_CASE("agent.run fails not_replayable in a replay runtime before anything starts", "[replay]") {
  auto const world  = space{};
  auto const replay = world.replay(std::make_shared<rec::file const>());
  auto const ran    = replay->start("agent-call", "{}", "agent");
  INFO(ran.out_ << ran.err_);
  auto const run = parse(ran.out_);
  CHECK(text_at(run, "/status") == "failed");
  CHECK(ran.out_.contains("not_replayable"));
  CHECK(world.vendor_calls() == 0);
  // Its effect row names the substitute.
  auto const effects = replay->cli({"--json", "run", "effects", text_at(run, "/id")});
  CHECK(effects.out_.contains(R"("capability":"agent.run")"));
  CHECK(effects.out_.contains(R"("implementation":"replay")"));
  CHECK(effects.out_.contains(R"("state":"failed")"));
}

TEST_CASE("a replay runtime serves substitutes for turn.call, agent.run and session.run, and no real model capability",
          "[replay]") {
  auto const world  = space{};
  auto const replay = world.replay(std::make_shared<rec::file const>());
  auto const live   = world.live();
  auto const label  = [](engine::runtime::runtime_options const& options, std::string_view name) {
    auto const found = std::ranges::find(options.capabilities_, name, [](auto const& each) { return each->descriptor().name_; });
    REQUIRE(found != options.capabilities_.end());
    return (*found)->descriptor().implementation_;
  };
  CHECK(label(replay->options(), "turn.call") == "replay");
  CHECK(label(replay->options(), "agent.run") == "replay");
  CHECK(label(replay->options(), "session.run") == "replay");
  CHECK(label(live->options(), "turn.call") == "turn.call/headless@1");
  CHECK(label(live->options(), "agent.run") != "replay");
  // One capability of each name, and the reads and the store stay as they are.
  CHECK(std::ranges::count(replay->options().capabilities_, "turn.call",
                           [](auto const& each) { return each->descriptor().name_; }) == 1);
  CHECK(label(replay->options(), "workspace.read") == label(live->options(), "workspace.read"));
  CHECK(label(replay->options(), "store.put") == label(live->options(), "store.put"));
  // `session.run` is reserved in a live runtime; in replay its grant is allowed and its call refuses.
  auto const grants = std::vector<engine::store::capability_grant>{{.capability_ = "session.run", .limits_json_ = "{}"}};
  CHECK_FALSE(live->options().grant_policy_("local", grants).has_value());
  CHECK(replay->options().grant_policy_("local", grants).has_value());
}

TEST_CASE("recording export refuses what it cannot export and whom it may not serve", "[replay][export]") {
  auto const world = space{};
  auto const live  = world.live();
  // A run that captured metadata only: its turns have no payloads, and the command names the call.
  auto const thin =
      live->start("tool-loop", R"({"scenario":"turn-loop","max_turns":6})", "thin", {"--effects", R"({"capture":"metadata"})"});
  INFO(thin.out_ << thin.err_);
  REQUIRE(thin.code_ == 0);
  auto const root    = text_at(parse(thin.out_), "/id");
  auto const refused = live->cli({"recording", "export", root, "--out", (world.root() / "thin.jsonl").string()});
  CHECK(refused.code_ == 1);
  CHECK(refused.err_.contains("recorded without its payloads"));
  CHECK(refused.err_.contains("capture: metadata"));
  CHECK(refused.err_.contains("activity "));
  CHECK(refused.err_.contains(root));
  CHECK(refused.out_.empty());
  CHECK_FALSE(fs::exists(world.root() / "thin.jsonl"));
  // The root's owner only, and a run that does not exist is not found.
  auto const full = live->start("tool-loop", R"({"scenario":"turn-loop","max_turns":6})", "full");
  REQUIRE(full.code_ == 0);
  auto const mine  = text_at(parse(full.out_), "/id");
  auto const other = live->cli({"--principal", "mallory", "recording", "export", mine});
  CHECK(other.code_ == 1);
  CHECK(other.out_.empty());
  CHECK(other.err_.contains("not found"));
  auto const none = live->cli({"recording", "export", "01a27765-0000-7000-8000-000000000000"});
  CHECK(none.code_ == 1);
  CHECK(none.err_.contains("not found"));
  // A path that cannot be written is an error.
  CHECK(live->cli({"recording", "export", mine, "--out", (world.root() / "no-such-directory" / "x.jsonl").string()}).code_ == 1);
}

TEST_CASE("a run tree with no model turn exports an empty file and says so", "[replay][export]") {
  auto const world = space{};
  auto const live  = world.live();
  auto const ran   = live->start("agent-call", "{}", "agent");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const root   = text_at(parse(ran.out_), "/id");
  auto const output = live->cli({"recording", "export", root});
  CHECK(output.code_ == 0);
  CHECK(output.out_.empty());
  CHECK(output.err_.contains("no model turn"));
  CHECK(rec::parse(output.out_)->entries_.empty());
}

TEST_CASE("an anthropic turn replays with no key and no connection", "[replay][export]") {
  constexpr auto start =
      R"({"type":"message_start","message":{"id":"msg_1","type":"message","role":"assistant","model":"claude-opus-5-5","content":[],"usage":{"input_tokens":50,"cache_creation_input_tokens":0,"cache_read_input_tokens":0,"output_tokens":1}}})";
  auto       api   = fake_api{{
      events(
          {start,
           R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_01A","name":"read_file","input":{}}})",
           R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"path\":\"README.md\",\"offset\":null,\"length\":null}"}})",
           R"({"type":"content_block_stop","index":0})",
           R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":30}})",
           R"({"type":"message_stop"})"}),
      events({start, R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})",
              R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"{\"answer\":\"teal\"}"}})",
              R"({"type":"content_block_stop","index":0})",
              R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":8}})",
              R"({"type":"message_stop"})"}),
  }};
  auto const world = space{};
  auto const live  = world.live(api.base_url());
  auto const ran   = live->start("api-loop", "{}", "api");
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  REQUIRE(text_at(result, "/result/outcome") == "completed");
  REQUIRE(api.connections() == 2);
  auto const recorded = export_run(*live, text_at(result, "/id"), world.root() / "api.jsonl");
  CHECK(recorded->entries_.size() == 2);
  // The replay runtime holds no key and no address; the API is up, and nothing reaches it.
  auto const replay = world.replay(recorded);
  auto const again  = replay->start("api-loop", "{}", "api-replayed");
  INFO(again.out_ << again.err_);
  REQUIRE(again.code_ == 0);
  CHECK(text_at(parse(again.out_), "/result") == text_at(result, "/result"));
  CHECK(api.connections() == 2);
  auto const rows = stored_calls(replay->database(), text_at(parse(again.out_), "/id"));
  REQUIRE(rows.size() == 2);
  CHECK(std::ranges::all_of(rows, [](auto const& row) { return row.implementation_ == "replay" && row.vendor_ == "anthropic"; }));
}
