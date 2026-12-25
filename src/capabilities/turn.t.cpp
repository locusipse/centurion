// The model turn of `centurion.turn@1`: the grant, the content
// blocks and their pairing, the transcript byte for byte, the forced reply schema, the result, and one turn of each
// vendor against the fake `claude` and `codex`. No model is called.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.capabilities.session_stdout;
import centurion.capabilities.turn_contract;

namespace {

namespace contract = centurion::capabilities::agent_contract;
namespace runner   = centurion::capabilities::agent_run;
namespace turn     = centurion::capabilities::turn_contract;
namespace json     = centurion::engine::json;

constexpr auto grant =
    R"({"vendors":["claude","codex"],"models":{"claude":["sonnet"],"codex":["gpt-6.2-astra"]},"efforts":{"claude":["low"],"codex":["low"]},"max_budget_usd":0.5,"max_deadline_ms":600000,"max_run_tokens":{"codex":100000}})";

constexpr auto read_tool =
    R"({"name":"read_file","description":"Read one file of the repository.","input_schema":{"type":"object","required":["path","offset","length"],"additionalProperties":false,"properties":{"path":{"type":"string"},"offset":{"anyOf":[{"type":"integer"},{"type":"null"}]},"length":{"anyOf":[{"type":"integer"},{"type":"null"}]}}}})";

auto limits() -> turn::limits {
  auto checked = turn::validate_limits(grant);
  INFO((checked.has_value() ? std::string{} : checked.error()));
  REQUIRE(checked.has_value());
  return *checked;
}

auto user(std::string_view text) -> std::string {
  return std::format(R"({{"role":"user","content":[{{"type":"text","text":"{}"}}]}})", text);
}

auto request(std::string_view vendor, std::string_view messages, std::string_view extra = "") -> std::string {
  auto const model  = vendor == "claude" ? "sonnet" : "gpt-6.2-astra";
  auto const budget = vendor == "claude" ? R"(,"max_budget_usd":0.2)" : "";
  return std::format(R"({{"vendor":"{}","model":"{}","effort":"low","messages":[{}],"deadline_ms":60000{}{}}})", vendor, model,
                     messages, budget, extra);
}

auto valid(std::string const& text) -> turn::input {
  auto checked = turn::validate_input(text, limits());
  INFO(text << "\n" << (checked.has_value() ? std::string{} : checked.error()));
  REQUIRE(checked.has_value());
  return *checked;
}

auto refused(std::string const& text) -> std::string {
  auto checked = turn::validate_input(text, limits());
  INFO(text);
  REQUIRE_FALSE(checked.has_value());
  return checked.error();
}

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  INFO(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto at(json::document const& document, std::string_view pointer) -> std::string {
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

auto read(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>{file}, {}};
}

/// Sets an environment variable for one scope.
class env_guard {
  std::string                _name;
  std::optional<std::string> _old;

public:
  env_guard(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* old = ::getenv(_name.c_str())) {
      _old = old;
    }
    set(value);
  }
  ~env_guard() {
    set(_old);
  }
  env_guard(env_guard const&)                    = delete;
  auto operator=(env_guard const&) -> env_guard& = delete;

private:
  void set(std::optional<std::string> const& value) const {
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// The fakes, a log, an evidence root and an owner's CODEX_HOME holding a login.
class fixture {
  std::filesystem::path _root;
  mutable int           _runs{0};

public:
  std::filesystem::path log_;
  runner::options       settings_;

  fixture() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-turn-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directories(_root / "codex-home"));
    std::ofstream(_root / "codex-home" / "auth.json") << R"({"tokens":"x"})";
    log_              = _root / "fake.log";
    settings_.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    settings_.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    settings_.codex_          = CENTURION_FAKE_CODEX;
    settings_.worktrees_root_ = _root / "state" / "worktrees";
    settings_.evidence_root_  = _root / "state" / "evidence";
    settings_.environment_    = {{"FAKE_CLAUDE_LOG", log_.string()}, {"FAKE_CODEX_LOG", log_.string()}};
  }
  ~fixture() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_root, error);
  }
  fixture(fixture const&)                    = delete;
  auto operator=(fixture const&) -> fixture& = delete;

  [[nodiscard]] auto evidence() const -> std::filesystem::path {
    return settings_.evidence_root_;
  }
  [[nodiscard]] auto codex_home() const -> std::filesystem::path {
    return _root / "codex-home";
  }

  [[nodiscard]] auto run(turn::input const& call) const -> json::document {
    // Each turn is its own activity, with its own evidence; the first is act-1.
    auto const where = runner::scope{.root_run_id_ = "00000000-0000-4000-8000-000000000001",
                                     .run_id_      = "run-1",
                                     .activity_id_ = "act-" + std::to_string(++_runs),
                                     .origin_      = "file"};
    auto       ran   = runner::run_turn(where, turn::agent_input(call), settings_);
    REQUIRE(ran.has_value());
    auto const text = turn::to_result(call, ran->result_, {ran->backend_version_, ran->latency_ms_, "c0ffee"});
    REQUIRE(text.has_value());
    return parse(*text);
  }

  /// Each logged call's lines.
  [[nodiscard]] auto calls() const -> std::vector<std::vector<std::string>> {
    auto out  = std::vector<std::vector<std::string>>{};
    auto file = std::ifstream(log_);
    auto line = std::string{};
    while (std::getline(file, line)) {
      if (line == "call") {
        out.emplace_back();
      } else if (!out.empty()) {
        out.back().push_back(line);
      }
    }
    return out;
  }
};

auto has(std::vector<std::string> const& lines, std::string_view line) -> bool {
  return std::ranges::find(lines, line) != lines.end();
}

auto value_after(std::vector<std::string> const& lines, std::string_view flag) -> std::optional<std::string> {
  auto const it = std::ranges::find(lines, "arg=" + std::string{flag});
  if (it == lines.end() || std::next(it) == lines.end()) {
    return std::nullopt;
  }
  return std::next(it)->substr(4);
}

} // namespace

TEST_CASE("a turn's grant names vendors, models and efforts, and no repository", "[turn]") {
  CHECK(limits().codex_max_run_tokens_ == 100'000);
  CHECK_FALSE(
      turn::validate_limits(
          R"({"vendors":["claude"],"models":{"claude":["sonnet"]},"efforts":{"claude":["low"]},"max_deadline_ms":600000})")
          .has_value()); // claude needs a budget
  CHECK_FALSE(
      turn::validate_limits(
          R"({"vendors":["codex"],"models":{"codex":["m"]},"efforts":{"codex":["low"]},"max_deadline_ms":600000,"repository":"/r"})")
          .has_value());
  CHECK_FALSE(
      turn::validate_limits(
          R"({"vendors":["codex"],"models":{"codex":["m"]},"efforts":{"codex":["low"]},"max_deadline_ms":600000,"tools":["Read"]})")
          .has_value());
  CHECK(turn::validate_limits(
            R"({"vendors":["codex"],"models":{"codex":["m"]},"efforts":{"codex":["low"]},"max_deadline_ms":600000})")
            .has_value());
}

TEST_CASE("a turn is refused before launch outside its grant or with malformed blocks", "[turn]") {
  CHECK(valid(request("claude", user("hi"))).vendor_ == "claude");
  refused(R"({"vendor":"claude","model":"opus","effort":"low","messages":[)" + user("hi") +
          R"(],"deadline_ms":60000,"max_budget_usd":0.2})");
  refused(request("claude", user("hi"), R"(,"extra":1)"));
  refused(std::format(
      R"({{"vendor":"claude","model":"sonnet","effort":"low","messages":[{}],"deadline_ms":60000,"max_budget_usd":0.9}})",
      user("hi")));
  refused(
      std::format(R"({{"vendor":"claude","model":"sonnet","effort":"low","messages":[{}],"deadline_ms":60000}})", user("hi")));
  refused(std::format(
      R"({{"vendor":"codex","model":"gpt-6.2-astra","effort":"low","messages":[{}],"deadline_ms":60000,"max_budget_usd":0.1}})",
      user("hi")));
  refused(request("claude", R"({"role":"user","content":[{"type":"text"}]})"));
  refused(request("claude", R"({"role":"system","content":[{"type":"text","text":"x"}]})"));
  refused(request("claude", R"({"role":"user","content":[{"type":"json","value":1}]})"));
  refused(request("claude", R"({"role":"user","content":[{"type":"image","text":"x"}]})"));
  // The conversation ends with a user message.
  refused(request("claude", user("hi") + R"(,{"role":"assistant","content":[{"type":"text","text":"x"}]})"));
  refused(request("claude", user("hi"), std::format(R"(,"tools":[{},{}])", read_tool, read_tool)));
}

TEST_CASE("every tool_use is answered by exactly one tool_result in the next message", "[turn]") {
  auto const use =
      R"({"role":"assistant","content":[{"type":"tool_use","id":"a","name":"read_file","input":{"path":"x"}},{"type":"tool_use","id":"b","name":"read_file","input":{"path":"y"}}]})";
  auto const result = [](std::string_view id) {
    return std::format(
        R"({{"type":"tool_result","tool_use_id":"{}","content":[{{"type":"text","text":"ok"}}],"is_error":false}})", id);
  };
  valid(request("claude", user("q") + "," + use + R"(,{"role":"user","content":[)" + result("a") + "," + result("b") + "]}"));
  refused(request("claude", user("q") + "," + use + R"(,{"role":"user","content":[)" + result("a") + "]}"));
  refused(request("claude", user("q") + "," + use + R"(,{"role":"user","content":[)" + result("a") + "," + result("a") + "]}"));
  refused(request("claude", user("q") + "," + use + R"(,{"role":"user","content":[)" + result("a") + "," + result("b") + "," +
                                result("c") + "]}"));
  refused(request("claude", R"({"role":"user","content":[)" + result("a") + "]}"));
}

TEST_CASE("the transcript renders every block in a fixed form, byte for byte", "[turn]") {
  auto const call = valid(request(
      "claude",
      user("What colour?") +
          R"(,{"role":"assistant","content":[{"type":"text","text":"Let me look."},{"type":"tool_use","id":"tu_1","name":"read_file","input":{"path":"README.md"}}]},{"role":"user","content":[{"type":"tool_result","tool_use_id":"tu_1","content":[{"type":"text","text":"Teal."}],"is_error":false}]})"));
  CHECK(call.transcript_ == "<message role=\"user\">\n"
                            "What colour?\n"
                            "</message>\n"
                            "<message role=\"assistant\">\n"
                            "Let me look.\n"
                            "<block "
                            "type=\"tool_use\">{\"type\":\"tool_use\",\"id\":\"tu_1\",\"name\":\"read_file\",\"input\":{\"path\":"
                            "\"README.md\"}}</block>\n"
                            "</message>\n"
                            "<message role=\"user\">\n"
                            "<block "
                            "type=\"tool_result\">{\"type\":\"tool_result\",\"tool_use_id\":\"tu_1\",\"content\":[{\"type\":"
                            "\"text\",\"text\":\"Teal.\"}],\"is_error\":false}</block>\n"
                            "</message>\n");
  // Both vendors take the same transcript as their prompt.
  auto const codex = valid(request("codex", user("What colour?")));
  CHECK(turn::agent_input(codex).prompt_ == "<message role=\"user\">\nWhat colour?\n</message>\n");
}

TEST_CASE("a conversation of up to 256 KiB is sent whole; a longer request is refused", "[turn]") {
  CHECK(valid(request("claude", user(std::string(200'000, 'a')))).transcript_.size() > 200'000);
  refused(request("claude", user(std::string(270'000, 'a'))));
}

TEST_CASE("the reply schema offers an answer or the listed tools, in the strict subset", "[turn]") {
  CHECK_FALSE(turn::reply_schema(valid(request("claude", user("hi")))).has_value());
  auto const tools = valid(request("codex", user("hi"), std::format(R"(,"tools":[{}])", read_tool)));
  auto const reply = turn::reply_schema(tools);
  REQUIRE(reply.has_value());
  CHECK_FALSE(contract::strict_schema_violation(*reply).has_value());
  auto const schema = parse(*reply);
  CHECK(at(schema, "/required") == R"(["answer","tool_calls"])");
  CHECK(at(schema, "/properties/answer/anyOf/0/type") == "string");
  CHECK(at(schema, "/properties/tool_calls/anyOf/0/items/anyOf/0/properties/name/const") == "read_file");
  // OpenAI's strict mode wants a type beside every const.
  CHECK(at(schema, "/properties/tool_calls/anyOf/0/items/anyOf/0/properties/name/type") == "string");
  // A Codex turn whose response schema leaves the strict subset is refused; a Claude turn takes it.
  auto const loose = R"(,"response_schema":{"type":"object","properties":{"x":{"type":"string"}}})";
  CHECK(refused(request("codex", user("hi"), loose)).contains("strict subset"));
  valid(request("claude", user("hi"), loose));
  // A tool input schema with a `const` but no `type` is refused for Codex before launch, not by the vendor after it.
  auto const bare_const =
      R"(,"tools":[{"name":"pick","description":"Pick a mode.","input_schema":{"type":"object","properties":{"mode":{"const":"fast"}},"required":["mode"],"additionalProperties":false}}])";
  CHECK(refused(request("codex", user("hi"), bare_const)).contains("strict subset"));
  valid(request("claude", user("hi"), bare_const));
  auto const agent = turn::agent_input(tools);
  CHECK(agent.tools_.empty());
  CHECK_FALSE(agent.commands_);
  CHECK(agent.system_->ends_with(turn::turn_note));
}

TEST_CASE("a turn tells the model what each listed tool does and that it asks for one in its reply", "[turn]") {
  auto const call =
      valid(request("claude", user("What colour?"), std::format(R"(,"system":"Be brief.","tools":[{}])", read_tool)));
  auto const system = turn::agent_input(call).system_.value_or("");
  // The reply schema carries a tool's name and input only: its description reaches the model here or nowhere.
  CHECK(system.starts_with("Be brief.\n\n"));
  CHECK(system.contains(std::format("- read_file: {}", call.tools_.front().description_)));
  // A listed tool is not one of the vendor's: a model that calls it by name runs nothing and reads nothing.
  CHECK(system.contains("not functions you can call"));
  CHECK(system.ends_with(turn::turn_note));
  // A turn with no tool is told nothing about tools it does not have.
  auto const plain = turn::agent_input(valid(request("claude", user("hi"))));
  CHECK_FALSE(plain.system_->contains("not functions you can call"));
}

TEST_CASE("a Claude turn runs with no tool in an empty directory and returns content blocks", "[turn]") {
  auto const f = fixture{};
  SECTION("a text answer") {
    auto const result = f.run(valid(request("claude", user("@turn:turn-text"))));
    CHECK(at(result, "/outcome") == "completed");
    CHECK(at(result, "/content") == R"([{"type":"text","text":"hello"}])");
    CHECK(at(result, "/stop_reason") == "end_turn");
    CHECK(at(result, "/model_calls/0/kind") == "model");
    CHECK(at(result, "/model_calls/0/cost_usd") == "0.0055");
    CHECK(at(result, "/model_calls/0/backend_version").contains("Claude Code"));
    auto const calls = f.calls();
    REQUIRE(calls.size() == 1);
    CHECK(value_after(calls.front(), "--tools") == "");
    // Claude's event stream, as every version 2 Claude call reads it.
    CHECK(value_after(calls.front(), "--output-format") == "stream-json");
    CHECK(has(calls.front(), "arg=--verbose"));
    CHECK_FALSE(value_after(calls.front(), "--json-schema").has_value());
    // The transcript went on stdin: no argument holds it.
    CHECK(has(calls.front(), "prompt-from=stdin"));
    CHECK(std::ranges::none_of(calls.front(), [](std::string const& line) { return line.contains("<message role="); }));
    CHECK(std::ranges::find(calls.front(), "arg=--") == calls.front().end());
    auto const cwd = calls.front().front();
    CHECK(cwd.ends_with("/work"));
    CHECK(cwd.contains("centurion-call-act-1-"));
    // stderr is kept as evidence beside the call's files.
    CHECK(read(f.evidence() / "run-1" / "act-1.stderr") == "fake claude: a turn on stdin\n");
    // The directory is the call's, and it is gone after the call.
    CHECK_FALSE(std::filesystem::exists(cwd.substr(4)));
  }
  SECTION("a reply asking for a tool becomes tool_use blocks with Centurion's ids") {
    auto const result = f.run(valid(request("claude", user("@turn:turn-read"), std::format(R"(,"tools":[{}])", read_tool))));
    CHECK(at(result, "/outcome") == "completed");
    CHECK(at(result, "/stop_reason") == "tool_use");
    CHECK(at(result, "/content/0/type") == "tool_use");
    CHECK(at(result, "/content/0/id") == "tu_c0ffee_0");
    CHECK(at(result, "/content/0/name") == "read_file");
    CHECK(at(result, "/content/0/input/path") == "README.md");
    auto const calls = f.calls();
    REQUIRE(calls.size() == 1);
    for (auto const& line : calls.front()) {
      if (line.starts_with("arg=--json-schema=")) {
        CHECK(line.contains(R"("const":"read_file")"));
      }
    }
  }
  SECTION("a structured answer becomes a json block and the result's structured value") {
    auto const result = f.run(valid(request(
        "claude", user("@turn:turn-answer"),
        R"(,"response_schema":{"type":"object","required":["colour"],"additionalProperties":false,"properties":{"colour":{"type":"string"}}})")));
    CHECK(at(result, "/content") == R"([{"type":"json","value":{"colour":"teal"}}])");
    CHECK(at(result, "/structured/colour") == "teal");
  }
  SECTION("a reply with neither answer nor tool calls is invalid_output; an unlisted tool is left to the loop") {
    auto const tools = std::format(R"(,"tools":[{}])", read_tool);
    CHECK(at(f.run(valid(request("claude", user("@turn:turn-empty"), tools))), "/outcome") == "invalid_output");
    auto const unknown = f.run(valid(request("claude", user("@turn:turn-unknown-tool"), tools)));
    CHECK(at(unknown, "/outcome") == "completed");
    CHECK(at(unknown, "/content/0/name") == "write_file");
  }
  SECTION("a vendor that asks for a tool of its own is vendor_action_used") {
    auto const result = f.run(valid(request("claude", user("denial"))));
    CHECK(at(result, "/outcome") == "vendor_action_used");
    CHECK(at(result, "/content") == "[]");
  }
}

TEST_CASE("a Codex turn is refused, before it starts, when Codex does not hold its profile", "[turn]") {
  auto       f    = fixture{};
  auto const home = env_guard{"CODEX_HOME", f.codex_home().string()};
  f.settings_.environment_.emplace_back("FAKE_CODEX_SANDBOX", "leaks");
  auto const call  = valid(request(
      "codex", user("@turn:turn-answer"),
      R"(,"response_schema":{"type":"object","required":["colour"],"additionalProperties":false,"properties":{"colour":{"type":"string"}}})"));
  auto const where = runner::scope{
      .root_run_id_ = "00000000-0000-4000-8000-000000000001", .run_id_ = "run-1", .activity_id_ = "act-1", .origin_ = "file"};
  auto const ran = runner::run_turn(where, turn::agent_input(call), f.settings_);
  REQUIRE(ran.has_value());
  CHECK(ran->result_.outcome_ == contract::outcome::launch_failure);
  CHECK(ran->result_.reason_ == contract::launch_reason::codex_unbounded);
  CHECK(f.calls().empty());
}

TEST_CASE("a Codex turn runs read-only in an empty directory, and one that ran a command fails", "[turn]") {
  auto const f    = fixture{};
  auto const home = env_guard{"CODEX_HOME", f.codex_home().string()};
  auto const call = [&](std::string_view scenario) {
    return f.run(valid(request(
        "codex", user(scenario),
        R"(,"response_schema":{"type":"object","required":["colour"],"additionalProperties":false,"properties":{"colour":{"type":"string"}}})")));
  };
  SECTION("an answer") {
    auto const result = call("@turn:turn-answer");
    CHECK(at(result, "/outcome") == "completed");
    CHECK(at(result, "/structured/colour") == "teal");
    CHECK(at(result, "/model_calls/0/vendor") == "codex");
    // The turn's cost is the estimate from the list prices, with the billing that says so.
    CHECK(at(result, "/model_calls/0/billing") == "codex_list_price_estimate");
    CHECK(std::stod(at(result, "/model_calls/0/cost_usd")) == Catch::Approx(0.00364));
    CHECK(at(result, "/model_calls/0/usage/input_tokens") == "300");
    auto const calls = f.calls();
    REQUIRE(calls.size() == 1);
    CHECK_FALSE(has(calls.front(), "arg=--sandbox"));
    CHECK(has(calls.front(), R"(arg=default_permissions="centurion")"));
    // The call's directory is not a repository, and Codex refuses one without this flag.
    CHECK(has(calls.front(), "arg=--skip-git-repo-check"));
    CHECK(has(calls.front(), "prompt-from=stdin"));
    CHECK(std::ranges::none_of(calls.front(), [](std::string const& line) { return line.contains("<message role="); }));
    CHECK(value_after(calls.front(), "--") == "-");
    CHECK(calls.front().front().ends_with("/work"));
    CHECK(std::ranges::any_of(calls.front(), [](std::string const& line) { return line.starts_with("schema="); }));
  }
  SECTION("a command") {
    auto const result = call("@turn:turn-shell");
    CHECK(at(result, "/outcome") == "vendor_action_used");
    CHECK(at(result, "/content") == "[]");
  }
}

TEST_CASE("a turn from a definition that was not installed is refused", "[turn]") {
  auto const f   = fixture{};
  auto const ran = runner::run_turn(runner::scope{.root_run_id_ = "00000000-0000-4000-8000-000000000001",
                                                  .run_id_      = "run-1",
                                                  .activity_id_ = "act-1",
                                                  .origin_      = "generated"},
                                    turn::agent_input(valid(request("claude", user("hi")))), f.settings_);
  REQUIRE_FALSE(ran.has_value());
  CHECK(ran.error().code_ == "turn_admission_refused");
  CHECK(f.calls().empty());
}

TEST_CASE("a turn's grant may name anthropic, alone or with the CLI vendors", "[turn][anthropic]") {
  auto const alone = turn::validate_limits(
      R"({"vendors":["anthropic"],"models":{"anthropic":["claude-opus-5-5"]},"efforts":{"anthropic":["low","high"]},"max_deadline_ms":600000})");
  REQUIRE(alone);
  CHECK(alone->vendors_ == std::vector<std::string>{"anthropic"});
  CHECK(contract::for_vendor(alone->models_, "anthropic") == std::vector<std::string>{"claude-opus-5-5"});
  CHECK_FALSE(alone->max_budget_usd_);

  auto const mixed = turn::validate_limits(
      R"({"vendors":["claude","anthropic"],"models":{"claude":["sonnet"],"anthropic":["claude-opus-5-5"]},"efforts":{"claude":["low"],"anthropic":["low"]},"max_budget_usd":0.5,"max_deadline_ms":600000})");
  REQUIRE(mixed);
  CHECK(mixed->vendors_ == std::vector<std::string>{"claude", "anthropic"});
  CHECK(mixed->max_budget_usd_ == 0.5);

  auto const budgeted = turn::validate_limits(
      R"({"vendors":["anthropic"],"models":{"anthropic":["claude-opus-5-5"]},"efforts":{"anthropic":["low"]},"max_budget_usd":2,"max_deadline_ms":600000})");
  REQUIRE(budgeted);
  CHECK(budgeted->max_budget_usd_ == 2.0);

  for (
      auto const* refused : {
          R"({"vendors":["anthropic"],"models":{},"efforts":{"anthropic":["low"]},"max_deadline_ms":600000})",
          R"({"vendors":["anthropic"],"models":{"anthropic":["claude-opus-5-5"],"claude":["sonnet"]},"efforts":{"anthropic":["low"]},"max_deadline_ms":600000})",
          R"({"vendors":["anthropic","anthropic"],"models":{"anthropic":["claude-opus-5-5"]},"efforts":{"anthropic":["low"]},"max_deadline_ms":600000})",
          R"({"vendors":["anthropic"],"models":{"anthropic":["bad model"]},"efforts":{"anthropic":["low"]},"max_deadline_ms":600000})",
          R"({"vendors":["anthropic"],"models":{"anthropic":["claude-opus-5-5"]},"efforts":{"anthropic":["fast"]},"max_deadline_ms":600000})",
          R"({"vendors":["anthropic"],"models":{"anthropic":["claude-opus-5-5"]},"efforts":{"anthropic":["low"]},"max_deadline_ms":600000,"max_run_tokens":{"codex":5}})",
          R"({"vendors":["codex","anthropic"],"models":{"codex":["gpt-6.2-astra"]},"efforts":{"codex":["low"],"anthropic":["low"]},"max_deadline_ms":600000})",
      }) {
    INFO(refused);
    CHECK_FALSE(turn::validate_limits(refused));
  }
}

TEST_CASE("an anthropic turn's budget is optional and within the grant's; opaque blocks stay with anthropic",
          "[turn][anthropic]") {
  auto const granted = turn::validate_limits(
      R"({"vendors":["claude","anthropic"],"models":{"claude":["sonnet"],"anthropic":["claude-opus-5-5"]},"efforts":{"claude":["low"],"anthropic":["low"]},"max_budget_usd":0.5,"max_deadline_ms":600000})");
  REQUIRE(granted);
  auto const ask = [&](std::string_view vendor, std::string_view extra, std::string_view messages) {
    return turn::validate_input(
        std::format(R"({{"vendor":"{}","model":"{}","effort":"low","messages":{},"deadline_ms":60000{}}})", vendor,
                    vendor == "claude" ? "sonnet" : "claude-opus-5-5", messages, extra),
        *granted);
  };
  constexpr auto hello = R"([{"role":"user","content":[{"type":"text","text":"Hi"}]}])";
  CHECK(ask("anthropic", "", hello));
  CHECK(ask("anthropic", R"(,"max_budget_usd":0.5)", hello));
  CHECK_FALSE(ask("anthropic", R"(,"max_budget_usd":0.6)", hello));

  constexpr auto thought =
      R"([{"role":"user","content":[{"type":"text","text":"Hi"}]},{"role":"assistant","content":[{"type":"opaque","vendor":"anthropic","block":{"type":"thinking","thinking":"","signature":"c2ln"}},{"type":"text","text":"Hello"}]},{"role":"user","content":[{"type":"text","text":"And?"}]}])";
  auto const claude = ask("claude", R"(,"max_budget_usd":0.5)", thought);
  REQUIRE(claude);
  // The CLI vendors never see another vendor's data.
  CHECK_FALSE(claude->transcript_.contains("c2ln"));
  CHECK(claude->transcript_ == "<message role=\"user\">\nHi\n</message>\n<message role=\"assistant\">\nHello\n</message>\n"
                               "<message role=\"user\">\nAnd?\n</message>\n");

  for (
      auto const* bad : {
          R"([{"role":"user","content":[{"type":"opaque","vendor":"anthropic","block":{"type":"thinking"}}]}])",
          R"([{"role":"user","content":[{"type":"text","text":"Hi"}]},{"role":"assistant","content":[{"type":"opaque","vendor":"other","block":{"type":"thinking"}}]},{"role":"user","content":[{"type":"text","text":"x"}]}])",
          R"([{"role":"user","content":[{"type":"text","text":"Hi"}]},{"role":"assistant","content":[{"type":"opaque","vendor":"anthropic","block":{"type":"text"}}]},{"role":"user","content":[{"type":"text","text":"x"}]}])",
      }) {
    INFO(bad);
    CHECK_FALSE(ask("anthropic", "", bad));
  }
}

TEST_CASE("an opaque block reaches no CLI vendor's transcript", "[turn][anthropic]") {
  auto const messages =
      R"([{"role":"user","content":[{"type":"text","text":"Hi"}]},)"
      R"({"role":"assistant","content":[{"type":"opaque","vendor":"anthropic","block":{"type":"thinking","thinking":"secret","signature":"c2ln"}},{"type":"text","text":"Hello"}]},)"
      R"({"role":"user","content":[{"type":"text","text":"And?"}]}])";
  auto const transcript = turn::render_transcript(messages);
  REQUIRE(transcript);
  CHECK(transcript->contains("Hello"));
  CHECK(transcript->contains("And?"));
  CHECK_FALSE(transcript->contains("opaque"));
  CHECK_FALSE(transcript->contains("c2ln"));
  CHECK_FALSE(transcript->contains("secret"));
}

TEST_CASE("a CLI turn's progress arrives while it runs: its text, then its usage", "[turn]") {
  auto const f = fixture{};
  for (auto const* vendor : {"claude", "codex"}) {
    CAPTURE(vendor);
    using clock      = std::chrono::steady_clock;
    auto       seen  = std::vector<std::pair<clock::time_point, centurion::capabilities::session_stdout::live_progress>>{};
    auto const call  = valid(request(vendor, user("@turn:turn-slow")));
    auto const where = runner::scope{.root_run_id_ = "00000000-0000-4000-8000-000000000001",
                                     .run_id_      = "run-1",
                                     .activity_id_ = std::string{"slow-"} + vendor,
                                     .origin_      = "file"};
    auto       ran   = runner::run_turn(where, turn::agent_input(call), f.settings_,
                                        [&](auto const& now) { seen.emplace_back(clock::now(), now); });
    auto const ended = clock::now();
    REQUIRE(ran.has_value());
    auto const text = turn::to_result(call, ran->result_, {ran->backend_version_, ran->latency_ms_, "c0ffee"});
    REQUIRE(text.has_value());
    CHECK(at(parse(*text), "/outcome") == "completed");
    REQUIRE_FALSE(seen.empty());
    // The first progress comes early: the row exists while the turn runs. How
    // soon after the call it comes depends on how long the machine takes to start the vendor's process, so it is judged
    // against the turn's end: the vendor sleeps for two seconds after its first lines, and the row must exist for most of
    // that time.
    CHECK(ended - seen.front().first > std::chrono::seconds{1});
    // At most one progress a second, whatever else the machine is doing; only the last, given when the turn ends, is not
    // held to the limit. Load can stretch a gap, never shorten it.
    for (auto at = std::size_t{1}; at + 1 < seen.size(); ++at) {
      CHECK(seen[at].first - seen[at - 1].first > std::chrono::milliseconds{900});
    }
    // A Claude turn's text, a Codex turn's first message (its reply until another follows).
    auto const shown = [&](auto const& each) { return std::string_view{vendor} == "claude" ? each.text_ : each.reply_; };
    auto const first = std::ranges::find_if(seen, [&](auto const& each) { return !shown(each.second).empty(); });
    REQUIRE(first != seen.end());
    // The vendor wrote it before it slept for two seconds; it went out within the second the limit allows, not when the
    // turn ended. Where the second falls depends on when the machine started the vendor, so it is judged against the
    // turn's end, not the call's start.
    CHECK(ended - first->first > std::chrono::milliseconds{500});
    CHECK(shown(first->second) == (std::string_view{vendor} == "claude" ? "Working on the turn." : "Thinking it over."));
    CHECK(seen.back().second.usage_.output_tokens_.has_value());
  }
}

TEST_CASE("a Claude turn asks for partial messages, and its StructuredOutput reply arrives before it ends", "[turn]") {
  auto const f     = fixture{};
  using clock      = std::chrono::steady_clock;
  auto       seen  = std::vector<std::pair<clock::time_point, centurion::capabilities::session_stdout::live_progress>>{};
  auto const call  = valid(request("claude", user("@turn:turn-reply"), std::format(R"(,"tools":[{}])", read_tool)));
  auto const where = runner::scope{
      .root_run_id_ = "00000000-0000-4000-8000-000000000001", .run_id_ = "run-1", .activity_id_ = "reply", .origin_ = "file"};
  auto ran = runner::run_turn(where, turn::agent_input(call), f.settings_,
                              [&](auto const& now) { seen.emplace_back(clock::now(), now); });
  REQUIRE(ran.has_value());
  auto const calls = f.calls();
  REQUIRE_FALSE(calls.empty());
  CHECK(has(calls.front(), "arg=--include-partial-messages"));
  REQUIRE_FALSE(seen.empty());
  CHECK(std::ranges::any_of(seen, [](auto const& each) { return each.second.text_ == "Working on the turn."; }));
  auto const replied = std::ranges::find_if(seen, [](auto const& each) { return !each.second.reply_.empty(); });
  REQUIRE(replied != seen.end());
  CHECK(replied->second.reply_.contains(R"("tool_calls":[{"name":"read_file")"));
  CHECK(std::ranges::none_of(seen.back().second.tools_, [](auto const& use) { return use.tool_ == "StructuredOutput"; }));
}
