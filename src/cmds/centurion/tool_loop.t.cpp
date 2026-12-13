// The tool loop of the workflow library (ADR-0111 section 4; proposal 0023, C4), through the command tree as the binary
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
import centurion.host.agent_run;
import centurion.host.anthropic_turn;

namespace {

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
    auto settings            = centurion::host::agent_run::options{};
    settings.claude_         = CENTURION_FAKE_CLAUDE;
    settings.worktrees_root_ = _root / "state/worktrees";
    settings.evidence_root_  = _root / "state/evidence";
    settings.environment_    = {{"FAKE_CLAUDE_LOG", log().string()}};
    _options                 = centurion::host::runtime_options(_root / "centurion.db", _registry, settings);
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
    write(bundle / "bundle.json",
          std::format(R"({{"schema_version":1,"name":"tool-loop","version":1,"entry":"main.lua","lua_version":"5.5",)"
                      R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
                      R"("required":{{"scenario":"string","max_turns":"number"}}}},"authorized_principals":["local"],"grants":[)"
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

// A fake Messages API on 127.0.0.1 (ADR-0116): one scripted event stream per connection, in order; it keeps each request.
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
    auto settings            = centurion::host::agent_run::options{};
    settings.worktrees_root_ = _root / "state/worktrees";
    settings.evidence_root_  = _root / "state/evidence";
    _options                 = centurion::host::runtime_options(
        _root / "centurion.db", _registry, settings, {},
        centurion::host::anthropic_turn::settings{.api_key_ = "sk-ant-test-0000", .base_url_ = base_url});
    auto const bundle = _root / "bundle";
    write(bundle / "bundle.json",
          std::format(
              R"({{"schema_version":1,"name":"api-loop","version":1,"entry":"main.lua","lua_version":"5.5",)"
              R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":false,)"
              R"("required":{{}}}},"authorized_principals":["local"],"grants":[)"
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
