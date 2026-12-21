// Claude's commands under a grant: the version 2 argv of a call with commands, the
// `stream-json` grammar, the commands read from it, denied Bash calls recorded without ending the call,
// and the bounds of the result's commands list. Pure: no process.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capabilities.agent_contract;
import centurion.capabilities.session_stdout;

namespace {

namespace contract = centurion::capabilities::agent_contract;
namespace stdout_  = centurion::capabilities::session_stdout;
using contract::outcome;

// The tool names of a call's refused tool uses.
[[maybe_unused]] auto denied_tools(std::vector<contract::permission_denial> const& denials) -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  for (auto const& denial : denials) {
    names.push_back(denial.tool_);
  }
  return names;
}

constexpr auto limits_text =
    R"({"repository":"/work/repo","vendors":["claude"],"models":{"claude":["haiku"]},"efforts":{"claude":["low"]},"tools":["Read","Grep","Glob","Edit"],"max_budget_usd":1,"max_deadline_ms":1200000,"commands":{"claude":{"prefixes":[["make","test"],["git","diff","--stat"]],"max_command_ms":600000}}})";

auto claude_call(std::string_view extra = "", std::string_view limits = limits_text) -> contract::input {
  auto const granted = contract::validate_limits(limits);
  REQUIRE(granted.has_value());
  auto const text =
      R"({"contract":2,"vendor":"claude","prompt":"build it","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":900000)" +
      std::string{extra} + "}";
  auto const checked = contract::validate_input(text, *granted);
  INFO(text << (checked ? std::string{} : checked.error()));
  REQUIRE(checked.has_value());
  return *checked;
}

constexpr auto init    = R"({"type":"system","subtype":"init","session_id":"s1","tools":["Bash"]})";
constexpr auto session = R"("session_id":"6f1b2c3d-0000-4000-8000-000000000001")";

auto bash(std::string_view id, std::string_view command) -> std::string {
  return std::format(
      R"({{"type":"assistant","message":{{"role":"assistant","content":[{{"type":"tool_use","id":"{}","name":"Bash","input":{{"command":"{}"}}}}]}}}})",
      id, command);
}

auto answer(std::string_view id, std::string_view content, bool error) -> std::string {
  return std::format(
      R"({{"type":"user","message":{{"role":"user","content":[{{"type":"tool_result","tool_use_id":"{}","content":{},"is_error":{}}}]}}}})",
      id, content, error ? "true" : "false");
}

auto result_line(std::string_view denials = "[]", std::string_view tail = R"("result":"the answer")") -> std::string {
  return std::format(R"({{"type":"result","subtype":"success","is_error":false,{},"num_turns":3,"permission_denials":{},{}}})",
                     session, denials, tail);
}

auto stream(std::initializer_list<std::string_view> lines) -> std::string {
  auto out = std::string{};
  for (auto const line : lines) {
    out += line;
    out += '\n';
  }
  return out;
}

auto commands_stream() -> std::string {
  return stream(
      {init, bash("t1", "make test"), answer("t1", R"("all passed")", false), bash("t2", "make test"),
       answer("t2", R"("Exit code 2\nmake: *** [test] Error 2")", true), bash("t3", "curl https://example.invalid"),
       answer("t3", R"("Claude requested permissions to use Bash")", true),
       result_line(R"([{"tool_name":"Bash","tool_use_id":"t3","tool_input":{"command":"curl https://example.invalid"}}])")});
}

} // namespace

TEST_CASE("A Claude call with commands tells Claude its prefixes, after the author's system text",
          "[host][agent_contract][commands]") {
  constexpr auto note =
      "Bash runs only commands that start with one of these prefixes: `make test`, `git diff --stat`. Simple read-only "
      "commands such as `ls` and `cat` on files in the working directory also run. Run each command on its own: a "
      "command chained with `;`, `&&`, `||` or `|`, or run in a subshell, is refused as a whole when any part of it is "
      "refused. A refused command does not stop you; other commands still run. Commands have no network and write only "
      "in the working directory and their temporary directory.";
  auto const system = [](contract::input const& call) {
    auto const args = contract::argv("/opt/bin/claude", call);
    auto const found =
        std::ranges::find_if(args, [](std::string const& arg) { return arg.starts_with("--append-system-prompt="); });
    return found == args.end() ? std::string{} : found->substr(std::string_view{"--append-system-prompt="}.size());
  };
  CHECK(system(claude_call(R"(,"commands":true)")) == note);
  CHECK(system(claude_call(R"(,"commands":true,"system":"Be brief.")")) == std::string{"Be brief.\n\n"} + note);
  CHECK(system(claude_call(R"(,"system":"Be brief.")")) == "Be brief.");
  CHECK(system(claude_call()).empty());
}

TEST_CASE("A Claude call with commands adds Bash, one rule per prefix, the sandbox settings and the stream",
          "[host][agent_contract][commands]") {
  auto const paths = contract::claude_sandbox_paths{"/calls/c1", {"/tmp/claude-501/other", "/tmp/claude-501/s"}};
  auto const args  = contract::argv("/opt/bin/claude", claude_call(R"(,"commands":true,"tools":["Read","Edit"])"), paths);
  auto const at    = [&](std::string_view flag) {
    auto const found = std::ranges::find(args, flag);
    REQUIRE(found != args.end());
    REQUIRE(found + 1 != args.end());
    return *(found + 1);
  };
  CHECK(
      std::vector<std::string>(args.begin(), args.begin() + 7) ==
      std::vector<std::string>{"/opt/bin/claude", "-p", "--input-format", "text", "--output-format", "stream-json", "--verbose"});
  CHECK(at("--tools") == "Read,Edit,Bash");
  CHECK(at("--allowedTools") == "Read(./**),Edit(./**),Bash(make test:*),Bash(git diff --stat:*)");
  CHECK(at("--settings") == contract::claude_sandbox_settings(paths));
  CHECK(at("--permission-mode") == "dontAsk");
  CHECK(at("--permission-prompts") == "none");
  CHECK(std::ranges::find(args, "--restricted") != args.end());
  CHECK(args[args.size() - 2] == "--");
  CHECK(args.back() == "build it");

  // The sandbox: on, no unsandboxed escape, no automatic approval, no network domain, no Unix socket.
  auto const settings = contract::claude_sandbox_settings(paths);
  CHECK(settings.contains(R"("enabled":true)"));
  CHECK(settings.contains(R"("allowUnsandboxedCommands":false)"));
  CHECK(settings.contains(R"("autoAllowBashIfSandboxed":false)"));
  CHECK(settings.contains(R"("allowedDomains":[])"));
  CHECK(settings.contains(R"("allowUnixSockets":[])"));
  CHECK(settings.contains(R"("allowAllUnixSockets":false)"));
  // The filesystem: the call's directory writable, each directory of Claude Code's temporary
  // tree not.
  CHECK(settings.contains(
      R"("filesystem":{"allowWrite":["/calls/c1"],"denyWrite":["/tmp/claude-501/other","/tmp/claude-501/s"]})"));
  // With a directory to keep unread, `denyRead` follows `denyWrite`.
  auto const reading = contract::claude_sandbox_settings({"/calls/c1", {"/tmp/claude-501/s"}, {"/state/states"}});
  CHECK(reading.contains(
      R"("filesystem":{"allowWrite":["/calls/c1"],"denyWrite":["/tmp/claude-501/s"],"denyRead":["/state/states"]})"));
}

TEST_CASE("Without commands a version 2 Claude call reads the stream, with no Bash and no sandbox settings",
          "[host][agent_contract][commands]") {
  auto const v2 = contract::argv("/opt/bin/claude", claude_call());
  for (auto const& arg : v2) {
    CHECK_FALSE(arg.contains("Bash"));
    CHECK(arg != "--settings");
  }
  // Every version 2 Claude call keeps its event stream.
  CHECK(std::ranges::find(v2, "stream-json") != v2.end());
  CHECK(std::ranges::find(v2, "--verbose") != v2.end());
  CHECK(std::ranges::find(v2, "json") == v2.end());
}

TEST_CASE("A call's per-command timeout is the grant's, else its deadline", "[host][agent_contract][commands]") {
  CHECK(claude_call(R"(,"commands":true)").command_ms_ == 600'000);
  auto const no_timeout = std::string{limits_text}.replace(std::string{limits_text}.find(R"(,"max_command_ms":600000)"),
                                                           std::string_view{R"(,"max_command_ms":600000)"}.size(), "");
  CHECK(claude_call(R"(,"commands":true)", no_timeout).command_ms_ == 900'000);
  CHECK(claude_call(R"(,"commands":true)").command_prefixes_.size() == 2);
  CHECK(claude_call().command_prefixes_.empty());
}

TEST_CASE("A Claude stream with two runs and a denied command completes and records all three",
          "[host][agent_contract][commands]") {
  auto const out = contract::parse_claude_stream(commands_stream(), false, 0);
  CHECK(out.outcome_ == outcome::completed);
  CHECK(out.contract_ == 2);
  CHECK(out.vendor_ == "claude");
  CHECK(out.answer_ == "the answer");
  CHECK(out.permission_denials_.empty());
  REQUIRE(out.commands_.size() == 3);
  CHECK(out.commands_[0].command_ == "make test");
  CHECK(out.commands_[0].exit_code_ == 0);
  CHECK(out.commands_[0].status_ == "ran");
  CHECK(out.commands_[1].exit_code_ == 2);
  CHECK(out.commands_[1].status_ == "ran");
  CHECK(out.commands_[2].command_ == "curl https://example.invalid");
  CHECK_FALSE(out.commands_[2].exit_code_);
  CHECK(out.commands_[2].status_ == "denied");
  CHECK_FALSE(out.commands_truncated_);
  CHECK(out.session_id_ == "6f1b2c3d-0000-4000-8000-000000000001");
}

TEST_CASE("A denial of another tool still blocks the call", "[host][agent_contract][commands]") {
  auto const out = contract::parse_claude_stream(
      stream(
          {init,
           result_line(
               R"([{"tool_name":"Edit","tool_use_id":"t9"},{"tool_name":"Bash","tool_use_id":"t8","tool_input":{"command":"ls"}}])")}),
      false, 0);
  CHECK(out.outcome_ == outcome::blocked);
  CHECK(denied_tools(out.permission_denials_) == std::vector<std::string>{"Edit"});
  REQUIRE(out.commands_.size() == 1);
  CHECK(out.commands_[0].command_ == "ls");
  CHECK(out.commands_[0].status_ == "denied");
}

TEST_CASE("A Claude stream's other ends follow version 1's order", "[host][agent_contract][commands]") {
  CHECK(contract::parse_claude_stream(commands_stream(), false, 3).outcome_ == outcome::nonzero_exit);
  auto const schema = contract::parse_claude_stream(
      stream({init, result_line("[]", R"("result":"raw","structured_output":{"colour":"teal"})")}), true, 0);
  CHECK(schema.outcome_ == outcome::completed);
  CHECK(schema.structured_ == R"({"colour":"teal"})");
  CHECK_FALSE(schema.answer_);
  CHECK(contract::parse_claude_stream(stream({init, result_line("[]", R"("result":"raw")")}), true, 0).outcome_ ==
        outcome::schema_unmet);
  auto const failed = std::format(
      R"({{"type":"result","subtype":"error_during_execution","is_error":true,{},"permission_denials":[]}})", session);
  CHECK(contract::parse_claude_stream(stream({init, failed}), false, 1).outcome_ == outcome::vendor_failed);
  CHECK(contract::parse_claude_stream(std::string(contract::max_stream_bytes + 1, 'x'), false, 0).outcome_ ==
        outcome::output_limit);
}

TEST_CASE("A broken stream-json stream is invalid_stdout", "[host][agent_contract][commands]") {
  auto const invalid = [](std::string const& text) {
    return contract::parse_claude_stream(text, false, 0).outcome_ == outcome::invalid_stdout;
  };
  CHECK(invalid(stream({init, bash("t1", "make test")})));                        // no result line
  CHECK(invalid(stream({init, result_line(), result_line()})));                   // two result lines
  CHECK(invalid(stream({result_line()})));                                        // no init line
  CHECK(invalid(stream({init, result_line(), bash("t1", "make test")})));         // the result is not last
  CHECK(invalid(stream({init, "not json", result_line()})));                      // a line that is not JSON
  CHECK(invalid(stream({init, R"({"type":"user","type":"x"})", result_line()}))); // a repeated key
  CHECK(invalid(stream({init, R"({"message":{}})", result_line()})));             // no type
  CHECK(invalid(""));
  // Other events, and a later system line, are allowed between the init line and the result.
  CHECK(contract::parse_claude_stream(
            stream({init, R"({"type":"system","subtype":"status"})", R"({"type":"rate_limit_event"})", result_line()}), false, 0)
            .outcome_ == outcome::completed);
}

TEST_CASE("A Bash call with no result, or an error with no exit code, failed", "[host][session_stdout][commands]") {
  auto const read = stdout_::read_claude_stream(
      stream({init, bash("t1", "make test"), bash("t2", "sleep 900"),
              answer("t2", R"([{"type":"text","text":"Command timed out"}])", true), bash("t3", "false"),
              answer("t3", R"([{"type":"text","text":"Exit code 1"}])", true), result_line()}),
      contract::max_stream_bytes);
  REQUIRE(read.valid_);
  REQUIRE(read.commands_.size() == 3);
  CHECK(read.commands_[0].status_ == "failed");
  CHECK_FALSE(read.commands_[0].exit_code_);
  CHECK(read.commands_[1].status_ == "failed");
  CHECK(read.commands_[2].status_ == "ran");
  CHECK(read.commands_[2].exit_code_ == 1);
}

TEST_CASE("70 reported commands give 64 and commands_truncated", "[host][agent_contract][commands]") {
  auto lines = std::vector<std::string>{init};
  for (auto index = 0; index < 70; ++index) {
    lines.push_back(bash(std::format("t{}", index), "make test"));
    lines.push_back(answer(std::format("t{}", index), R"("ok")", false));
  }
  lines.push_back(result_line());
  auto text = std::string{};
  for (auto const& line : lines) {
    text += line + "\n";
  }
  auto out = contract::parse_claude_stream(text, false, 0);
  CHECK(out.outcome_ == outcome::completed);
  CHECK(out.commands_.size() == 64);
  CHECK(out.commands_truncated_);
}

TEST_CASE("The commands list stays within 24,576 encoded bytes", "[host][agent_contract][commands]") {
  auto value      = contract::result{};
  value.contract_ = 2;
  value.vendor_   = "claude";
  value.outcome_  = outcome::completed;
  for (auto index = 0; index < 64; ++index) {
    value.commands_.push_back({.command_ = std::string(600, 'c'), .exit_code_ = 0, .status_ = "ran"});
  }
  auto const text = contract::to_json(value);
  REQUIRE(text.has_value());
  CHECK(text->contains(R"("commands_truncated":true)"));
  auto const begin = text->find(R"("commands":[)") + std::string_view{R"("commands":)"}.size();
  auto const end   = text->find(R"(,"commands_truncated")");
  CHECK(end - begin <= contract::max_commands_bytes);
  // Each 512-byte command encodes as 555 bytes, and a comma: 44 entries fit.
  auto const entries = std::ranges::count(std::string_view{*text}.substr(begin, end - begin), '{');
  CHECK(entries == 44);
}
