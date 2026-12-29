// The tool loop of the workflow library, through the command tree as the binary
// composes it: an installed bundle calls wf.tool_loop with the read tool; the fake claude asks for one read, then two,
// then answers. Each model turn and each read is its own activity in the run's history, and the fake is called once per
// turn however often the workflow replays. No model is called.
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
import centurion.host;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.capabilities.anthropic_turn;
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

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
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

/// A repository, the fake claude and its log, and the composition the binary builds with the turn and read activities.
class loop_space {
  fs::path                                     _root;
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  loop_space() {
    auto pattern = (fs::temp_directory_path() / "centurion-tool-loop-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    write(repository() / "README.md", "Teal is the colour.\n");
    write(repository() / "src" / "main.c", "int main(void) { return 0; }\n");
    REQUIRE(shell("git init -q -b main '" + repository().string() + "' && git -C '" + repository().string() +
                  "' add -A && git -C '" + repository().string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    REQUIRE(centurion::host::add_turn_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_read_file_activity(*_registry).has_value());
    auto settings    = centurion::capabilities::agent_run::options{};
    settings.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    settings.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    settings.codex_          = CENTURION_FAKE_CODEX;
    settings.worktrees_root_ = _root / "state/worktrees";
    settings.evidence_root_  = _root / "state/evidence";
    settings.environment_    = {{"FAKE_CLAUDE_LOG", log().string()},
                                {"FAKE_CODEX_LOG", (_root / "codex.log").string()},
                                {"FAKE_CLAUDE_FILES", files().string()}};
    _options                 = ungated(centurion::host::runtime_options(_root / "centurion.db", _registry, settings));
    install();
  }
  loop_space(loop_space const&)                    = delete;
  auto operator=(loop_space const&) -> loop_space& = delete;
  ~loop_space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "centurion.db";
  }
  /// Where a test puts the file lists the fake claude answers a diff summary with.
  [[nodiscard]] auto files() const -> fs::path {
    return _root / "files";
  }
  /// Installs the diff-summary example as it is checked in.
  auto install_diff_summary() const -> void {
    auto const installed = cli({"bundle", "install", (fs::path{CENTURION_EXAMPLES} / "diff-summary").string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }
  /// A directory holding a Codex login, for `CODEX_HOME`.
  [[nodiscard]] auto codex_home() const -> fs::path {
    write(_root / "codex-home" / "auth.json", R"({"tokens":"x"})");
    return _root / "codex-home";
  }
  [[nodiscard]] auto log() const -> fs::path {
    return _root / "fake.log";
  }

  /// The calls the fake claude logged.
  [[nodiscard]] auto vendor_calls() const -> std::size_t {
    auto file  = std::ifstream{log()};
    auto line  = std::string{};
    auto count = std::size_t{};
    while (std::getline(file, line)) {
      count += line == "call" ? 1 : 0;
    }
    return count;
  }

  auto install() const -> void {
    auto const bundle = _root / "bundle";
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"tool-loop","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
            R"("required":{{"scenario":"string","max_turns":"number"}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"turn.call","limits":{{"vendors":["claude"],"models":{{"claude":["sonnet"]}},)"
            R"("efforts":{{"claude":["low"]}},"max_budget_usd":0.5,"max_deadline_ms":120000}}}},)"
            R"({{"capability":"workspace.read","limits":{{"repository":{}}}}}]}})",
            quote(repository().string())));
    write(bundle / "main.lua", R"lua(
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
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);

    // Two Codex turns in one run: an answer, then one in which Codex ran a command of its own.
    auto const codex = _root / "codex-bundle";
    write(
        codex / "bundle.json",
        R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"name":"codex-turns","version":1,"entry":"main.lua","lua_version":"5.5",)"
        R"("engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":false,"required":{}},)"
        R"("authorized_principals":["local"],"needs":[{"capability":"turn.call","limits":{"vendors":["codex"],)"
        R"("models":{"codex":["gpt-6.2-astra"]},"efforts":{"codex":["low"]},"max_deadline_ms":120000}}]})");
    write(codex / "main.lua", R"lua(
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
    auto const codex_installed = cli({"bundle", "install", codex.string()});
    INFO(codex_installed.out_ << codex_installed.err_);
    REQUIRE(codex_installed.code_ == 0);
  }

  /// Installs the authoring plugin's read-and-answer example with its repository placeholder replaced, as its reader would.
  auto install_example() const -> void {
    auto const     source      = fs::path{CENTURION_EXAMPLES} / "read-and-answer";
    auto const     copy        = _root / "example";
    auto           in          = std::ifstream{source / "bundle.json", std::ios::binary};
    auto           manifest    = std::string{std::istreambuf_iterator<char>{in}, {}};
    constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
    auto const     at          = manifest.find(placeholder);
    REQUIRE(at != std::string::npos);
    manifest.replace(at, placeholder.size(), repository().string());
    write(copy / "bundle.json", manifest);
    auto main = std::ifstream{source / "main.lua", std::ios::binary};
    write(copy / "main.lua", std::string{std::istreambuf_iterator<char>{main}, {}});
    auto const installed = cli({"bundle", "install", copy.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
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

  [[nodiscard]] auto start(std::string_view scenario, int max_turns, std::string const& key) const -> json::document {
    auto const ran = cli({"--json", "run", "start", "tool-loop", "--input",
                          std::format(R"({{"scenario":"{}","max_turns":{}}})", scenario, max_turns), "--wait", "--timeout", "60",
                          "--local", "--key", key});
    INFO(ran.out_ << ran.err_);
    REQUIRE(ran.code_ == 0);
    return parse(ran.out_);
  }
};

// A fake Messages API on 127.0.0.1: one scripted event stream per connection, in order; it keeps each request.
class fake_api {
  int                      _listener{-1};
  int                      _port{};
  std::vector<std::string> _requests;
  std::mutex               _mutex;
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
        {
          auto const lock = std::scoped_lock{_mutex};
          _requests.push_back(request.substr(request.find("\r\n\r\n") + 4));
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
  /// The request bodies, in order.
  [[nodiscard]] auto bodies() -> std::vector<std::string> {
    auto const lock = std::scoped_lock{_mutex};
    return _requests;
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

/// A repository and a composition whose `anthropic` vendor talks to @p api.
class api_loop_space {
  fs::path                                     _root;
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  explicit api_loop_space(std::string const& base_url) {
    auto pattern = (fs::temp_directory_path() / "centurion-api-loop-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    write(_root / "repo" / "README.md", "Teal is the colour.\n");
    REQUIRE(shell("git init -q -b main '" + (_root / "repo").string() + "' && git -C '" + (_root / "repo").string() +
                  "' add -A && git -C '" + (_root / "repo").string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    REQUIRE(centurion::host::add_turn_activity(*_registry).has_value());
    REQUIRE(centurion::host::add_read_file_activity(*_registry).has_value());
    auto settings            = centurion::capabilities::agent_run::options{};
    settings.worktrees_root_ = _root / "state/worktrees";
    settings.evidence_root_  = _root / "state/evidence";
    _options                 = ungated(centurion::host::runtime_options(
        _root / "centurion.db", _registry, settings, {},
        centurion::capabilities::anthropic_turn::settings{.api_key_ = "sk-ant-test-0000", .base_url_ = base_url}));
    auto const bundle        = _root / "bundle";
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"api-loop","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
            R"("required":{{}}}},"authorized_principals":["local"],"needs":[)"
            R"({{"capability":"turn.call","limits":{{"vendors":["anthropic"],"models":{{"anthropic":["claude-opus-5-5"]}},)"
            R"("efforts":{{"anthropic":["low"]}},"max_budget_usd":1,"max_deadline_ms":120000}}}},)"
            R"({{"capability":"workspace.read","limits":{{"repository":{}}}}}]}})",
            quote((_root / "repo").string())));
    write(bundle / "main.lua", R"lua(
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
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }
  api_loop_space(api_loop_space const&)                    = delete;
  auto operator=(api_loop_space const&) -> api_loop_space& = delete;
  ~api_loop_space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto database() const -> fs::path {
    return _root / "centurion.db";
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

/// The `model_calls` rows Centurion's store holds for a root run, read as a reader would.
auto stored_calls(fs::path const& database, std::string_view root) -> std::vector<centurion::store::model_call_row> {
  auto opened = centurion::store::open_reader(centurion::store::environment_location(database).value(),
                                              centurion::store::identity_of(database));
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto rows = centurion::store::model_calls((*opened)->connection_, root);
  REQUIRE(rows.has_value());
  return std::move(*rows);
}

/// Each `model_calls` entry of a run's result, read from the result's JSON.
struct recorded_call {
  std::string                  vendor_;
  std::string                  model_;
  std::optional<double>        cost_;
  std::optional<std::uint64_t> input_;
  std::optional<std::uint64_t> output_;
  std::uint64_t                latency_{};
};

auto recorded_calls(json::document const& result) -> std::vector<recorded_call> {
  auto       out  = std::vector<recorded_call>{};
  auto const list = result.root().at_pointer("/result/model_calls");
  REQUIRE(list.has_value());
  auto const array = list->get_array();
  REQUIRE(array.has_value());
  for (auto const entry : *array) {
    auto one    = recorded_call{};
    one.vendor_ = std::string{entry.at_key("vendor")->get<std::string_view>().value()};
    one.model_  = std::string{entry.at_key("model")->get<std::string_view>().value()};
    if (auto const cost = entry.at_key("cost_usd").and_then([](json::value v) { return v.get<double>(); })) {
      one.cost_ = *cost;
    }
    if (auto const usage = entry.at_key("usage")) {
      one.input_  = usage->at_key("input_tokens").and_then([](json::value v) { return v.get<std::uint64_t>(); }).value_or(0);
      one.output_ = usage->at_key("output_tokens").and_then([](json::value v) { return v.get<std::uint64_t>(); }).value_or(0);
    }
    one.latency_ = entry.at_key("latency_ms").and_then([](json::value v) { return v.get<std::uint64_t>(); }).value_or(0);
    out.push_back(std::move(one));
  }
  return out;
}

/// Checks that the store's rows for a run equal the calls the run's result recorded: the same vendors, models, usage, cost and
/// latency, one row each.
void check_rows_match(std::vector<centurion::store::model_call_row> rows, std::vector<recorded_call> recorded) {
  REQUIRE(rows.size() == recorded.size());
  auto const order = [](auto const& a, auto const& b) { return a.latency_ms_ < b.latency_ms_; };
  std::ranges::sort(rows, order);
  std::ranges::sort(recorded, [](auto const& a, auto const& b) { return a.latency_ < b.latency_; });
  for (auto index = std::size_t{}; index < rows.size(); ++index) {
    CAPTURE(index);
    CHECK(rows[index].kind_ == "model");
    CHECK(rows[index].implementation_ == "real");
    CHECK(rows[index].vendor_ == recorded[index].vendor_);
    CHECK(rows[index].model_ == recorded[index].model_);
    CHECK(rows[index].cost_usd_ == recorded[index].cost_);
    CHECK(rows[index].input_tokens_ == recorded[index].input_);
    CHECK(rows[index].output_tokens_ == recorded[index].output_);
    CHECK(rows[index].latency_ms_ == recorded[index].latency_);
  }
}

} // namespace

TEST_CASE("the tool loop runs on the anthropic vendor against a fake API, thinking kept in place", "[tool_loop][anthropic]") {
  constexpr auto start =
      R"({"type":"message_start","message":{"id":"msg_1","type":"message","role":"assistant","model":"claude-opus-5-5","content":[],"usage":{"input_tokens":50,"cache_creation_input_tokens":0,"cache_read_input_tokens":0,"output_tokens":1}}})";
  auto       api   = fake_api{{
      events(
          {start, R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":""}})",
           R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"c2ln"}})",
           R"({"type":"content_block_stop","index":0})",
           R"({"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"toolu_01A","name":"read_file","input":{}}})",
           R"({"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"path\":\"README.md\",\"offset\":null,\"length\":null}"}})",
           R"({"type":"content_block_stop","index":1})",
           R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":30}})",
           R"({"type":"message_stop"})"}),
      events({start, R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})",
              R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"{\"answer\":\"teal\"}"}})",
              R"({"type":"content_block_stop","index":0})",
              R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":8}})",
              R"({"type":"message_stop"})"}),
  }};
  auto const space = api_loop_space{api.base_url()};
  auto const ran =
      space.cli({"--json", "run", "start", "api-loop", "--input", "{}", "--wait", "--timeout", "60", "--local", "--key", "api"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  CHECK_FALSE(ran.out_.contains("sk-ant-test-0000"));
  auto const result = parse(ran.out_);
  CHECK(text_at(result, "/status") == "completed");
  CHECK(text_at(result, "/result/outcome") == "completed");
  CHECK(text_at(result, "/result/structured/answer") == "teal");
  CHECK(text_at(result, "/result/model_calls/0/vendor") == "anthropic");
  CHECK(text_at(result, "/result/model_calls/1/billing") == "api_list_price");
  CHECK(text_at(result, "/result/tool_calls/0/key") == "phase-0.loop-1.turn-1.call-toolu_01A");
  CHECK(text_at(result, "/result/tool_calls/0/outcome") == "read");
  // The second request sent the thinking block back in place, then the API's tool call id with its result.
  auto const bodies = api.bodies();
  REQUIRE(bodies.size() == 2);
  auto const second = parse(bodies[1]);
  CHECK(text_at(second, "/messages/1/content/0") == R"({"signature":"c2ln","thinking":"","type":"thinking"})");
  CHECK(text_at(second, "/messages/1/content/1/id") == "toolu_01A");
  CHECK(text_at(second, "/messages/2/content/0/tool_use_id") == "toolu_01A");
  CHECK(text_at(second, "/messages/2/content/0/content/0/text").contains("Teal is the colour."));
  // The system prompt and tools are byte for byte the same on both turns, so the cached prefix and the thinking hold.
  auto const first = parse(bodies[0]);
  CHECK(text_at(first, "/system") == text_at(second, "/system"));
  CHECK(text_at(first, "/tools") == text_at(second, "/tools"));

  // Each finished turn is one row of the store, equal to the result's own `model_calls` entry, and priced.
  auto const root = text_at(result, "/id");
  auto const rows = stored_calls(space.database(), root);
  check_rows_match(rows, recorded_calls(result));
  REQUIRE(rows.size() == 2);
  CHECK(rows[0].billing_ == "api_list_price");
  CHECK(rows[0].cost_usd_.has_value());
  CHECK(rows[0].outcome_ == "completed");
  auto const metrics = parse(space.cli({"--json", "run", "metrics", root}).out_);
  CHECK(text_at(metrics, "/models/0/vendor") == "anthropic");
  CHECK(text_at(metrics, "/models/0/model") == "claude-opus-5-5");
  CHECK(text_at(metrics, "/models/0/calls") == "2");
  CHECK(text_at(metrics, "/models/0/tokens/input") == "100");
  CHECK(text_at(metrics, "/models/0/tokens/output") == "38");
  CHECK(text_at(metrics, "/models/0/unpriced_calls") == "0");
}

TEST_CASE("the tool loop reads files as activities until the model answers", "[tool_loop]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space  = loop_space{};
  auto const result = space.start("turn-loop", 6, "one");
  CHECK(text_at(result, "/status") == "completed");
  CHECK(text_at(result, "/result/outcome") == "completed");
  CHECK(text_at(result, "/result/structured/answer") == "teal");
  // Three turns: one read, then two reads in one turn, then the answer.
  CHECK(text_at(result, "/result/model_calls").starts_with("[{"));
  auto const calls = parse(text_at(result, "/result/model_calls"));
  CHECK(calls.root().get_array()->size() == 3);
  auto const tools = parse(text_at(result, "/result/tool_calls"));
  REQUIRE(tools.root().get_array()->size() == 3);
  CHECK(text_at(result, "/result/tool_calls/0/key") ==
        "phase-0.loop-1.turn-1.call-" + text_at(result, "/result/tool_calls/0/id"));
  CHECK(text_at(result, "/result/tool_calls/1/key").starts_with("phase-0.loop-1.turn-2.call-"));
  CHECK(text_at(result, "/result/tool_calls/2/failed") == "false");
  CHECK(text_at(result, "/result/tool_calls/0/outcome") == "read");
  // The conversation: question, ask, results, ask, results, answer. The reads returned the files.
  CHECK(parse(text_at(result, "/result/messages")).root().get_array()->size() == 6);
  CHECK(text_at(result, "/result/messages/2/content/0/content/0/value/content") == "Teal is the colour.\n");
  CHECK(text_at(result, "/result/messages/4/content/0/content/0/value/content") == "Teal");
  CHECK(text_at(result, "/result/messages/4/content/1/content/0/value/content") == "int main(void) { return 0; }\n");
  // The fake ran once per turn: replaying the workflow after each activity read the turns from history.
  CHECK(space.vendor_calls() == 3);
  // Each turn is one row of the store, equal to the result's own `model_calls` entry, and `run metrics` sums them.
  auto const root = text_at(result, "/id");
  check_rows_match(stored_calls(space.database(), root), recorded_calls(result));
  auto const metrics = space.cli({"--json", "run", "metrics", root});
  REQUIRE(metrics.code_ == 0);
  auto const summed = parse(metrics.out_);
  CHECK(text_at(summed, "/total/calls") == "3");
  CHECK(text_at(summed, "/models/0/vendor") == "claude");
  CHECK(text_at(summed, "/models/0/outcomes") == R"({"completed":3})");
  // The root's owner only: another principal does not see the run.
  auto const other = space.cli({"--principal", "mallory", "run", "metrics", root});
  CHECK(other.code_ == 1);
  CHECK(other.out_.empty());
  // The history holds the three turns and the three reads as activities, under their keys.
  auto const run     = text_at(result, "/id");
  auto const history = space.cli({"--json", "run", "history", run});
  REQUIRE(history.code_ == 0);
  for (auto const* turn : {"phase-0.loop-1.turn-1", "phase-0.loop-1.turn-2", "phase-0.loop-1.turn-3"}) {
    CAPTURE(turn);
    CHECK(history.out_.contains(std::format(R"("command_key":"{}")", turn)));
  }
  for (auto index = 0; index < 3; ++index) {
    auto const key = text_at(result, std::format("/result/tool_calls/{}/key", index));
    CAPTURE(key);
    CHECK(history.out_.contains(std::format(R"("command_key":"{}")", key)));
  }
#endif
}

TEST_CASE("the tool loop stops at its turn limit with the conversation so far", "[tool_loop]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space  = loop_space{};
  auto const result = space.start("turn-loop", 2, "limit");
  CHECK(text_at(result, "/result/outcome") == "turn_limit");
  CHECK(parse(text_at(result, "/result/model_calls")).root().get_array()->size() == 2);
  CHECK(space.vendor_calls() == 2);
#endif
}

TEST_CASE("an unknown tool goes back to the model as an error result, not a failed run", "[tool_loop]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space  = loop_space{};
  auto const result = space.start("turn-loop-unknown", 4, "unknown");
  CHECK(text_at(result, "/status") == "completed");
  CHECK(text_at(result, "/result/outcome") == "completed");
  CHECK(text_at(result, "/result/structured/answer") == "told");
  CHECK(text_at(result, "/result/tool_calls/0/name") == "write_file");
  CHECK(text_at(result, "/result/tool_calls/0/failed") == "true");
  CHECK(text_at(result, "/result/tool_calls/0/outcome") == "unknown_tool");
  CHECK(text_at(result, "/result/messages/2/content/0/is_error") == "true");
  CHECK(text_at(result, "/result/messages/2/content/0/content/0/text") == "There is no tool named write_file.");
#endif
}

TEST_CASE("the read-and-answer example installs and answers through the fake claude", "[tool_loop][example]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = loop_space{};
  space.install_example();
  auto const ran = space.cli({"--json", "run", "start", "example-read-and-answer", "--input",
                              R"({"question":"What colour? @turn:turn-loop"})", "--wait", "--timeout", "60", "--local"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(text_at(result, "/status") == "completed");
  CHECK(text_at(result, "/result/answer") == "teal");
  CHECK(text_at(result, "/result/turns") == "3");
  CHECK(text_at(result, "/result/reads") == "3");
  CHECK(space.vendor_calls() == 3);
#endif
}

TEST_CASE("a Codex turn, and one that ran a command of its own, each write one row", "[tool_loop][model_calls]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = loop_space{};
  auto const home  = scoped_environment{"CODEX_HOME", space.codex_home().string()};
  auto const ran   = space.cli(
      {"--json", "run", "start", "codex-turns", "--input", "{}", "--wait", "--timeout", "60", "--local", "--key", "codex"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(text_at(result, "/status") == "completed");
  CHECK(text_at(result, "/result") == R"({"outcomes":["completed","vendor_action_used"]})");
  auto const rows = stored_calls(space.database(), text_at(result, "/id"));
  REQUIRE(rows.size() == 2);
  for (auto const& row : rows) {
    CHECK(row.kind_ == "model");
    CHECK(row.vendor_ == "codex");
    // Codex reports tokens and no cost: the row carries an estimate from the list prices.
    CHECK(row.billing_ == "codex_list_price_estimate");
    CHECK(row.cost_usd_.value_or(0.0) > 0.0);
    CHECK(row.input_tokens_ == 300);
  }
  // Each outcome is the turn's own, the failed one included: its call reached the vendor.
  CHECK(std::ranges::count(rows, "completed", &centurion::store::model_call_row::outcome_) == 1);
  CHECK(std::ranges::count(rows, "vendor_action_used", &centurion::store::model_call_row::outcome_) == 1);
  auto const metrics = parse(space.cli({"--json", "run", "metrics", text_at(result, "/id")}).out_);
  CHECK(text_at(metrics, "/models/0/calls") == "2");
  CHECK(text_at(metrics, "/models/0/unpriced_calls") == "0");
  CHECK(std::stod(text_at(metrics, "/models/0/cost_usd")) > 0.0);
  CHECK(text_at(metrics, "/models/0/cost_estimated_usd") == text_at(metrics, "/models/0/cost_usd"));
  CHECK(text_at(metrics, "/models/0/subscription_calls") == "0");
#endif
}

namespace {

// A rename, a deletion, a path with spaces, one Git quotes, a path that is the start of another, a binary file and a
// change of mode: every form a changed file takes in a diff. The hunk's `--- ` line is a removed line, not a path.
constexpr auto odd_diff = std::string_view{R"diff(diff --git a/src/old name.c b/src/new name.c
similarity index 100%
rename from src/old name.c
rename to src/new name.c
diff --git a/gone.txt b/gone.txt
deleted file mode 100644
index 1111111..0000000
--- a/gone.txt
+++ /dev/null
@@ -1 +0,0 @@
--- a/not-a-file.txt
diff --git "a/caf\303\251 \"x\".txt" "b/caf\303\251 \"x\".txt"
index 1111111..2222222 100644
--- "a/caf\303\251 \"x\".txt"
+++ "b/caf\303\251 \"x\".txt"
@@ -1 +1 @@
-one
+two
diff --git a/src/foo b/src/foo
new file mode 100644
index 0000000..e69de29
diff --git a/src/foo.c b/src/foo.c
index 1111111..2222222 100644
--- a/src/foo.c
+++ b/src/foo.c
@@ -1 +1 @@
-a
+b
diff --git a/logo.png b/logo.png
index 1111111..2222222 100644
Binary files a/logo.png and b/logo.png differ
diff --git a/run me.sh b/run me.sh
old mode 100644
new mode 100755
)diff"};

constexpr auto every_file =
    std::string_view{R"(["src/new name.c","gone.txt","café \"x\".txt","src/foo","src/foo.c","logo.png","run me.sh"])"};

/// Runs the installed diff-summary example over `odd_diff`.
auto summarise(loop_space const& space) -> outcome {
  auto const home = scoped_environment{"CODEX_HOME", space.codex_home().string()};
  auto       out  = engine::json::writer{};
  out.begin_object().key("diff").value(odd_diff).end_object();
  auto const input = out.finish();
  REQUIRE(input.has_value());
  return space.cli({"--json", "run", "start", "example-diff-summary", "--input", *input, "--wait", "--timeout", "60", "--local"});
}

} // namespace

TEST_CASE("the diff-summary example sends a summary back until it names every changed file", "[tool_loop][example]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = loop_space{};
  space.install_diff_summary();
  // `src/foo.c` is listed and `src/foo` is not: one path does not stand for another it starts.
  write(space.files() / "first", R"(["gone.txt","src/foo.c","logo.png"])");
  write(space.files() / "again", every_file);
  auto const ran = summarise(space);
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(text_at(result, "/status") == "completed");
  CHECK(text_at(result, "/result/sent_back") == "1");
  CHECK(text_at(result, "/result/files/3") == "src/foo");
  auto       file  = std::ifstream{space.files() / "asked"};
  auto const asked = std::string{std::istreambuf_iterator<char>{file}, {}};
  for (auto const* missing : {"\"src/new name.c\"", "\"src/foo\"", "\"run me.sh\"", "\"café \\\"x\\\".txt\""}) {
    INFO(missing);
    CHECK(asked.contains(missing));
  }
#endif
}

TEST_CASE("the diff-summary example fails after two returns that still leave a changed file out", "[tool_loop][example]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = loop_space{};
  space.install_diff_summary();
  write(space.files() / "first", R"(["gone.txt"])");
  write(space.files() / "again", R"(["gone.txt","src/foo.c"])");
  auto const ran = summarise(space);
  INFO(ran.out_ << ran.err_);
  auto const result = parse(ran.out_);
  CHECK(text_at(result, "/status") == "failed");
  CHECK(text_at(result, "/error/code") == "files_not_named");
  CHECK(ran.out_.contains("src/foo"));
  // The summary, its revision and two returns: the limit is reached and no further turn is made.
  CHECK(space.vendor_calls() == 4);
#endif
}

TEST_CASE("the diff-summary example reads the files of a diff at its size limit", "[tool_loop][example]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = loop_space{};
  space.install_diff_summary();
  auto diff = std::string{"diff --git a/long b/long\n--- a/long\n+++ b/long\n@@ -1 +1 @@\n"};
  while (diff.size() < 65'000) {
    diff += "+x\n";
  }
  write(space.files() / "first", R"(["long"])");
  auto const home = scoped_environment{"CODEX_HOME", space.codex_home().string()};
  auto       out  = engine::json::writer{};
  out.begin_object().key("diff").value(std::string_view{diff}).end_object();
  auto const input = out.finish();
  REQUIRE(input.has_value());
  auto const ran =
      space.cli({"--json", "run", "start", "example-diff-summary", "--input", *input, "--wait", "--timeout", "60", "--local"});
  INFO(ran.err_);
  CHECK(text_at(parse(ran.out_), "/status") == "completed");
#endif
}

TEST_CASE("the diff-summary example reads long quoted names, combined diffs and refuses a path that is not UTF-8",
          "[tool_loop][example]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = loop_space{};
  space.install_diff_summary();
  auto const home = scoped_environment{"CODEX_HOME", space.codex_home().string()};
  auto const run  = [&](std::string_view diff, std::string_view listed) {
    write(space.files() / "first", listed);
    write(space.files() / "again", listed);
    auto out = engine::json::writer{};
    out.begin_object().key("diff").value(diff).end_object();
    auto const input = out.finish();
    REQUIRE(input.has_value());
    return space.cli(
        {"--json", "run", "start", "example-diff-summary", "--input", *input, "--wait", "--timeout", "60", "--local"});
  };
  SECTION("forty quoted names of thirty characters each") {
    // Each name is ten times U+6F22, as Git quotes it: every byte an octal escape.
    auto diff   = std::string{};
    auto listed = std::string{"["};
    for (auto file = 10; file < 50; ++file) {
      auto quoted = std::string{};
      auto plain  = std::string{};
      for (auto at = 0; at < 30; ++at) {
        quoted += R"(\346\274\242)";
        plain += "\xE6\xBC\xA2";
      }
      diff += std::format("diff --git \"a/{0}{1}\" \"b/{0}{1}\"\n--- \"a/{0}{1}\"\n+++ \"b/{0}{1}\"\n@@ -1 +1 @@\n-a\n+b\n",
                          quoted, file);
      listed += std::format("{}\"{}{}\"", file == 10 ? "" : ",", plain, file);
    }
    listed += "]";
    REQUIRE(diff.size() < 65'536);
    auto const ran = run(diff, listed);
    INFO(ran.err_);
    auto const result = parse(ran.out_);
    CHECK(text_at(result, "/status") == "completed");
    CHECK(text_at(result, "/result/sent_back") == "0");
  }
  SECTION("a combined diff of a merge conflict is a file of its own") {
    auto const diff = std::string_view{"diff --git a/z b/z\nold mode 100644\nnew mode 100755\n"
                                       "diff --cc foo\nindex 1111111,2222222..0000000\n--- a/foo\n+++ b/foo\n"
                                       "@@@ -1,1 -1,1 +1,5 @@@\n++<<<<<<< HEAD\n"
                                       "diff --combined bar\nindex 1111111,2222222..3333333\n"};
    auto const ran  = run(diff, R"(["none"])");
    INFO(ran.out_ << ran.err_);
    auto const result = parse(ran.out_);
    CHECK(text_at(result, "/error/code") == "files_not_named");
    for (auto const* missing : {R"(\"z\")", R"(\"foo\")", R"(\"bar\")"}) {
      INFO(missing);
      CHECK(ran.out_.contains(missing));
    }
  }
  SECTION("a diff without its a/ and b/ prefixes") {
    for (auto const* header : {"diff --git src/foo.c src/foo.c\n--- src/foo.c\n+++ src/foo.c\n",
                               "diff --git \"src/a\\tb\" \"src/a\\tb\"\nold mode 100644\nnew mode 100755\n"}) {
      auto const ran = run(header, R"(["x"])");
      INFO(ran.out_ << ran.err_);
      auto const result = parse(ran.out_);
      CHECK(text_at(result, "/error/code") == "diff_without_prefixes");
      CHECK(space.vendor_calls() == 0);
    }
  }
  SECTION("a path that is not UTF-8") {
    auto const ran = run("diff --git \"a/caf\\351.txt\" \"b/caf\\351.txt\"\nold mode 100644\nnew mode 100755\n", R"(["x"])");
    INFO(ran.out_ << ran.err_);
    auto const result = parse(ran.out_);
    CHECK(text_at(result, "/error/code") == "path_not_utf8");
    CHECK(space.vendor_calls() == 0);
  }
#endif
}
