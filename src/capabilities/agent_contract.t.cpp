// Exercises the agent activity's pure contract: limits, input, argv, stdout parsing and the result encoding.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.json;
import centurion.capabilities.agent_contract;
import centurion.capabilities.session_stdout;

namespace {

namespace contract = centurion::capabilities::agent_contract;
namespace json     = centurion::engine::json;

// The tool names of a call's refused tool uses.
[[maybe_unused]] auto denied_tools(std::vector<contract::permission_denial> const& denials) -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  for (auto const& denial : denials) {
    names.push_back(denial.tool_);
  }
  return names;
}

using contract::outcome;

constexpr auto good_limits =
    R"({"repository":"/work/repo","vendors":["claude"],"models":["haiku","sonnet"],"efforts":["low","high"],"tools":["Read","Grep","Glob","Edit"],"max_budget_usd":2,"max_deadline_ms":1200000})";

auto limits_with(std::string_view key, std::string_view value) -> std::string {
  auto const document = json::document::parse(good_limits);
  auto       w        = json::writer{};
  w.begin_object();
  for (auto const entry : *document->root().get_object()) {
    w.key(entry.key_);
    if (entry.key_ == key) {
      auto const replacement = json::document::parse(value);
      w.value(replacement->root());
    } else {
      w.value(entry.value_);
    }
  }
  return *w.end_object().finish();
}

auto granted() -> contract::limits {
  return *contract::validate_limits(good_limits);
}

auto input_text(std::string_view extra = {}) -> std::string {
  auto text = std::string{
      R"({"vendor":"claude","prompt":"hello","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":600000)"};
  if (!extra.empty()) {
    text += ",";
    text += extra;
  }
  return text + "}";
}

auto refused(std::string_view text) -> bool {
  return !contract::validate_input(text, granted()).has_value();
}

auto reason(std::string_view text) -> std::string {
  auto const checked = contract::validate_input(text, granted());
  return checked ? std::string{} : checked.error();
}

// The probe results of Claude Code 2.1.339, with their volatile fields kept as the vendor writes them.
constexpr auto probe_text =
    R"({"duration_api_ms":923,"stop_reason":"end_turn","session_id":"574c9248-0f78-4d4b-9d69-9a4b859c6305","total_cost_usd":0.0039595,"usage":{"input_tokens":2,"cache_creation_input_tokens":19187,"cache_read_input_tokens":11990,"output_tokens":4,"service_tier":"standard"},"modelUsage":{"claude-haiku-5-5":{"inputTokens":2,"outputTokens":4,"costUSD":0.0039595}},"permission_denials":[],"terminal_reason":"completed","is_error":false,"num_turns":1,"subtype":"success","result":"ok","type":"result","duration_ms":1015,"uuid":"e68526fe","credential_expires_at":"2026-12-13T21:47:19.876Z"})";
constexpr auto probe_structured =
    R"({"stop_reason":"tool_use","session_id":"7feae75d-a5ac-497a-a3e5-a8d26d49d11d","total_cost_usd":0.005487700000000001,"usage":{"input_tokens":2,"cache_creation_input_tokens":27255,"cache_read_input_tokens":0,"output_tokens":73},"modelUsage":{"claude-haiku-5-5":{"inputTokens":2}},"permission_denials":[],"is_error":false,"num_turns":2,"subtype":"success","result":"{\"ok\":true}","structured_output":{"ok":true},"type":"result","duration_ms":1166,"credential_expires_at":"2026-12-13T21:47:19.876Z"})";

auto envelope(std::string_view subtype, bool is_error, std::string_view denials, std::string_view rest) -> std::string {
  auto text = std::format(R"({{"type":"result","subtype":"{}","is_error":{},"permission_denials":{},"session_id":"s-1")", subtype,
                          is_error, denials);
  if (!rest.empty()) {
    text += ",";
    text += rest;
  }
  return text + "}";
}

} // namespace

TEST_CASE("The schemas are canonical JSON with stable digests", "[host][agent_contract]") {
  for (auto const schema : {contract::input_schema_json(), contract::result_schema_json(), contract::limits_schema_json()}) {
    auto const document = json::document::parse(schema);
    REQUIRE(document);
    CHECK(*json::minify(document->root()) == schema);
  }
  CHECK(contract::input_schema_sha256().size() == 64);
  CHECK(contract::input_schema_sha256() != contract::result_schema_sha256());
  CHECK(contract::result_schema_sha256() != contract::limits_schema_sha256());
  CHECK(contract::limits_schema_sha256() == contract::limits_schema_sha256());
  CHECK(contract::implementation == "agent.run/claude-headless@1");
}

TEST_CASE("Grant limits are closed and bounded", "[host][agent_contract]") {
  auto const ok = contract::validate_limits(good_limits);
  REQUIRE(ok);
  CHECK(ok->repository_ == "/work/repo");
  CHECK(contract::for_vendor(ok->models_, "claude") == std::vector<std::string>{"haiku", "sonnet"});
  CHECK(ok->tools_.size() == 4);
  CHECK(ok->max_budget_usd_ == 2.0);
  CHECK(ok->max_deadline_ms_ == 1'200'000);

  CHECK_FALSE(contract::validate_limits(""));
  CHECK_FALSE(contract::validate_limits("[]"));
  CHECK_FALSE(contract::validate_limits("{}"));
  CHECK_FALSE(contract::validate_limits(std::string{good_limits}.insert(1, R"("extra":1,)")));
  CHECK_FALSE(contract::validate_limits(std::string{good_limits}.insert(1, R"("tools":["Read"],)")));

  // Bounds, each at and beyond its edge.
  CHECK(contract::validate_limits(limits_with("max_budget_usd", "20")));
  CHECK(contract::validate_limits(limits_with("max_budget_usd", "0.0001")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_budget_usd", "20.01")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_budget_usd", "50")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_budget_usd", "0")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_budget_usd", "-1")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_budget_usd", R"("2")")));
  CHECK(contract::validate_limits(limits_with("max_deadline_ms", "1000")));
  CHECK(contract::validate_limits(limits_with("max_deadline_ms", "1500000")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_deadline_ms", "999")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_deadline_ms", "1500001")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_deadline_ms", "3600000")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_deadline_ms", "1000.5")));
  CHECK_FALSE(contract::validate_limits(limits_with("max_deadline_ms", "1e6")));
}

TEST_CASE("Grant limits refuse Bash and every other tool", "[host][agent_contract]") {
  CHECK(contract::validate_limits(limits_with("tools", R"(["Read","Grep","Glob","Edit","Write"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("tools", R"(["Read","Bash"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("tools", R"(["Bash"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("tools", R"(["WebFetch"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("tools", R"(["mcp__x"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("tools", R"(["Read","Read"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("tools", "[]")));
  CHECK_FALSE(contract::validate_limits(limits_with("tools", R"("Read")")));
}

TEST_CASE("Grant limits need a normalized absolute repository", "[host][agent_contract]") {
  for (auto const path : {"relative/repo", "repo", ".", "", "/work/../repo", "/work/./repo", "/work//repo", "/work/repo/",
                          "/work/repo/.", "/work/repo/..", "/", "/work/re\\u0000po", "/work/re\\npo"}) {
    CAPTURE(path);
    auto const value = std::format("\"{}\"", path);
    CHECK_FALSE(contract::validate_limits(limits_with("repository", value)));
  }
  CHECK_FALSE(contract::validate_limits(limits_with("repository", "7")));
  CHECK_FALSE(contract::validate_limits(limits_with("repository", std::format("\"/{}\"", std::string(5000, 'a')))));
}

TEST_CASE("Grant limits bound vendors, models and efforts", "[host][agent_contract]") {
  CHECK_FALSE(contract::validate_limits(limits_with("vendors", R"(["codex"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("vendors", R"(["claude","claude"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("vendors", "[]")));
  CHECK_FALSE(contract::validate_limits(limits_with("models", "[]")));
  CHECK_FALSE(contract::validate_limits(limits_with("models", R"(["a","a"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("models", R"(["-x"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("models", R"(["a b"])")));
  CHECK(contract::validate_limits(limits_with("models", std::format(R"(["{}"])", std::string(64, 'a')))));
  CHECK_FALSE(contract::validate_limits(limits_with("models", std::format(R"(["{}"])", std::string(65, 'a')))));
  auto many = std::string{"["};
  for (auto i = 0; i < 17; ++i) {
    many += std::format("{}\"m{}\"", i == 0 ? "" : ",", i);
  }
  auto sixteen = many.substr(0, many.rfind(',')) + "]";
  CHECK(contract::validate_limits(limits_with("models", sixteen)));
  CHECK_FALSE(contract::validate_limits(limits_with("models", many + "]")));
  CHECK_FALSE(contract::validate_limits(limits_with("efforts", R"(["extreme"])")));
  CHECK_FALSE(contract::validate_limits(limits_with("efforts", "[]")));
  CHECK(contract::validate_limits(limits_with("efforts", R"(["low","medium","high","xhigh","max"])")));
}

TEST_CASE("A repository is verified on disk", "[host][agent_contract]") {
  auto const base = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                    std::format("agent-contract-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  auto const work = base / "work";
  auto const bare = base / "bare";
  std::filesystem::create_directories(work / ".git");
  std::filesystem::create_directories(bare);
  std::filesystem::create_directory_symlink(work, base / "link");

  CHECK(contract::verify_repository(work));
  CHECK_FALSE(contract::verify_repository(bare));
  CHECK_FALSE(contract::verify_repository(base / "missing"));
  CHECK_FALSE(contract::verify_repository(base / "link"));
  CHECK_FALSE(contract::verify_repository(work / ".git" / ".." / ".git"));
  std::filesystem::remove_all(base);
}

TEST_CASE("An input applies its defaults and carries its fields", "[host][agent_contract]") {
  auto const call = contract::validate_input(input_text(), granted());
  REQUIRE(call);
  CHECK(call->vendor_ == "claude");
  CHECK(call->prompt_ == "hello");
  CHECK(call->model_ == "haiku");
  CHECK(call->effort_ == "low");
  CHECK(call->tools_ == std::vector<std::string>{"Read", "Grep", "Glob"});
  CHECK_FALSE(call->schema_);
  CHECK_FALSE(call->system_);
  CHECK(call->max_budget_usd_ == 0.5);
  CHECK(call->deadline_ms_ == 600'000);

  auto const full = contract::validate_input(
      input_text(R"("tools":["Edit","Read"],"system":"be brief","schema":{ "type" : "object", "properties":{} })"), granted());
  REQUIRE(full);
  CHECK(full->tools_ == std::vector<std::string>{"Edit", "Read"});
  CHECK(full->system_ == "be brief");
  CHECK(full->schema_ == R"({"type":"object","properties":{}})");
}

TEST_CASE("An input is closed", "[host][agent_contract]") {
  CHECK(refused(R"([])"));
  CHECK(refused(""));
  CHECK(refused("not json"));
  CHECK(refused(input_text(R"("unknown":1)")));
  CHECK(refused(input_text(R"("vendor":"claude")"))); // repeated key
  CHECK(refused(R"({"vendor":"claude","prompt":"x","model":"haiku","effort":"low","max_budget_usd":1})"));
  CHECK(refused(R"({"vendor":"claude","prompt":"x","model":"haiku","effort":"low","deadline_ms":5000})"));
  CHECK(refused(R"({"prompt":"x","model":"haiku","effort":"low","max_budget_usd":1,"deadline_ms":5000})"));
  CHECK_FALSE(reason(input_text(R"("unknown":1)")).empty());
  CHECK(reason(input_text(R"("unknown":1)")).find("unknown") != std::string::npos);
}

TEST_CASE("An input's vendor, model and effort must be granted", "[host][agent_contract]") {
  auto replaced = [](std::string_view key, std::string_view value) {
    auto       text   = input_text();
    auto const marker = std::format("\"{}\":", key);
    auto const at     = text.find(marker) + marker.size();
    auto const end    = text.find_first_of(",}", text.find('"', at) == at ? text.find('"', at + 1) + 1 : at);
    text.replace(at, end - at, value);
    return text;
  };
  CHECK_FALSE(refused(replaced("model", R"("sonnet")")));
  CHECK(refused(replaced("model", R"("opus")")));
  CHECK(refused(replaced("model", R"("")")));
  CHECK(refused(replaced("model", R"("-haiku")")));
  CHECK(refused(replaced("model", R"("hai ku")")));
  CHECK(refused(replaced("model", "5")));
  CHECK_FALSE(refused(replaced("effort", R"("high")")));
  CHECK(refused(replaced("effort", R"("medium")"))); // a level, but not granted
  CHECK(refused(replaced("effort", R"("extreme")")));
  CHECK(refused(replaced("vendor", R"("codex")")));
  CHECK(refused(replaced("vendor", "1")));
}

TEST_CASE("An input's tools are limited to the grant and exclude Bash", "[host][agent_contract]") {
  CHECK_FALSE(refused(input_text(R"("tools":["Read"])")));
  CHECK_FALSE(refused(input_text(R"("tools":["Edit"])")));
  CHECK(refused(input_text(R"("tools":["Write"])"))); // a tool, but not granted
  CHECK(refused(input_text(R"("tools":["Bash"])")));
  CHECK(refused(input_text(R"("tools":["Read","Bash"])")));
  CHECK(refused(input_text(R"("tools":["WebFetch"])")));
  CHECK(refused(input_text(R"("tools":[])")));
  CHECK(refused(input_text(R"("tools":["Read","Read"])")));
  CHECK(refused(input_text(R"("tools":"Read")")));
  // The default tools must be in the grant.
  auto const narrow = *contract::validate_limits(limits_with("tools", R"(["Edit"])"));
  CHECK_FALSE(contract::validate_input(input_text(), narrow));
  CHECK(contract::validate_input(input_text(R"("tools":["Edit"])"), narrow));
}

TEST_CASE("An input's budget and deadline lie within the grant", "[host][agent_contract]") {
  auto with = [](std::string_view budget, std::string_view deadline) {
    return std::format(
        R"({{"vendor":"claude","prompt":"x","model":"haiku","effort":"low","max_budget_usd":{},"deadline_ms":{}}})", budget,
        deadline);
  };
  CHECK_FALSE(refused(with("2", "1200000")));
  CHECK_FALSE(refused(with("0.0001", "1000")));
  CHECK(refused(with("2.0001", "5000")));
  CHECK(refused(with("0", "5000")));
  CHECK(refused(with("-0.5", "5000")));
  CHECK(refused(with(R"("1")", "5000")));
  CHECK(refused(with("1", "999")));
  CHECK(refused(with("1", "1200001")));
  CHECK(refused(with("1", "5000.5")));
  CHECK(refused(with("1", "-5000")));
  CHECK(refused(with("1", R"("5000")")));
}

TEST_CASE("An input's text fields keep their bounds", "[host][agent_contract]") {
  auto with_prompt = [](std::string const& prompt) {
    return std::format(
        R"({{"vendor":"claude","prompt":"{}","model":"haiku","effort":"low","max_budget_usd":1,"deadline_ms":5000}})", prompt);
  };
  CHECK_FALSE(refused(with_prompt(std::string(65'536, 'a'))));
  CHECK(refused(with_prompt(std::string(65'537, 'a'))));
  CHECK(refused(with_prompt("")));
  CHECK(refused(with_prompt("a\\u0000b")));
  CHECK_FALSE(refused(with_prompt("caf\\u00e9 \\ud83d\\ude00")));
  CHECK(refused(with_prompt("\\ud83d"))); // a lone surrogate is not UTF-8
  CHECK(refused(R"({"vendor":"claude","prompt":5,"model":"haiku","effort":"low","max_budget_usd":1,"deadline_ms":5000})"));

  CHECK_FALSE(refused(input_text(std::format(R"("system":"{}")", std::string(16'384, 's')))));
  CHECK(refused(input_text(std::format(R"("system":"{}")", std::string(16'385, 's')))));
  CHECK(refused(input_text(R"("system":"")")));
  CHECK(refused(input_text(R"("system":"a\u0000b")")));
  CHECK(refused(input_text(R"("system":5)")));

  // A schema is an object whose minified form is at most 16,384 bytes. {"d":"<n a's>"} is n + 8 bytes.
  CHECK_FALSE(refused(input_text(std::format(R"("schema":{{"d":"{}"}})", std::string(16'376, 'a')))));
  CHECK(refused(input_text(std::format(R"("schema":{{"d":"{}"}})", std::string(16'377, 'a')))));
  CHECK(refused(input_text(R"("schema":[])")));
  CHECK(refused(input_text(R"("schema":"{}")")));
  CHECK(refused(input_text(R"("schema":null)")));
}

TEST_CASE("The whole input is at most 131072 minified bytes", "[host][agent_contract]") {
  // Prompt 65,536 + system 16,384 + schema 16,384 stay inside the bound; padding the schema's own keys cannot.
  auto const prompt = std::string(65'536, 'p');
  auto const system = std::string(16'384, 's');
  auto const schema = std::format(R"({{"d":"{}"}})", std::string(16'376, 'a'));
  auto const text   = std::format(
      R"({{"vendor":"claude","prompt":"{}","model":"haiku","effort":"low","max_budget_usd":1,"deadline_ms":5000,"system":"{}","schema":{}}})",
      prompt, system, schema);
  CHECK(text.size() < 131'072);
  CHECK_FALSE(refused(text));
  // Whitespace is not counted: the bound is on the minified form.
  CHECK_FALSE(refused(std::string(1'000, ' ') + input_text() + std::string(1'000, '\n')));
  CHECK(refused(std::string(2 * 1024 * 1024, ' ') + input_text()));
}

TEST_CASE("The argv has its exact order", "[host][agent_contract]") {
  auto const call = *contract::validate_input(
      input_text(R"("tools":["Read","Edit"],"system":"be brief","schema":{"type":"object"})"), granted());
  CHECK(contract::argv("/usr/local/bin/claude", call) == std::vector<std::string>{"/usr/local/bin/claude",
                                                                                  "-p",
                                                                                  "--input-format",
                                                                                  "text",
                                                                                  "--output-format",
                                                                                  "json",
                                                                                  "--model",
                                                                                  "haiku",
                                                                                  "--effort",
                                                                                  "low",
                                                                                  "--permission-mode",
                                                                                  "dontAsk",
                                                                                  "--permission-prompts",
                                                                                  "none",
                                                                                  "--restricted",
                                                                                  "--strict-mcp-config",
                                                                                  "--mcp-config",
                                                                                  R"({"mcpServers":{}})",
                                                                                  "--setting-sources=",
                                                                                  "--disable-slash-commands",
                                                                                  "--no-session-persistence",
                                                                                  "--max-budget-usd",
                                                                                  "0.5",
                                                                                  "--tools",
                                                                                  "Read,Edit",
                                                                                  "--allowedTools",
                                                                                  "Read(./**),Edit(./**)",
                                                                                  "--disallowedTools",
                                                                                  "Edit(./.git),Edit(./.git/**)",
                                                                                  "--append-system-prompt=be brief",
                                                                                  R"(--json-schema={"type":"object"})",
                                                                                  "--",
                                                                                  "hello"});

  auto const plain = contract::argv("/c", *contract::validate_input(input_text(), granted()));
  CHECK(plain.size() == 29);
  CHECK(plain[plain.size() - 2] == "--");
  CHECK(plain.back() == "hello");
  CHECK(std::ranges::none_of(plain, [](std::string const& item) {
    return item.starts_with("--append-system-prompt") || item.starts_with("--json-schema");
  }));
  CHECK(std::ranges::find(plain, "Read,Grep,Glob") != plain.end());
  CHECK(std::ranges::find(plain, "Read(./**)") != plain.end());
}

TEST_CASE("The permission rules name only Read and Edit, which Claude Code matches", "[host][agent_contract]") {
  auto const all   = *contract::validate_limits(limits_with("tools", R"(["Read","Grep","Glob","Edit","Write"])"));
  auto const rules = [&](std::string_view tools) {
    auto const call = contract::validate_input(input_text(std::format(R"("tools":{})", tools)), all);
    REQUIRE(call.has_value());
    auto const args  = contract::argv("/c", *call);
    auto const found = std::ranges::find(args, "--allowedTools");
    REQUIRE(found + 1 < args.end());
    return *(found + 1);
  };
  CHECK(rules(R"(["Read","Write"])") == "Read(./**),Edit(./**)");
  CHECK(rules(R"(["Read","Grep","Glob"])") == "Read(./**)");
  CHECK(rules(R"(["Edit","Write"])") == "Edit(./**)");
  CHECK(rules(R"(["Write","Glob"])") == "Read(./**),Edit(./**)");
  CHECK(rules(R"(["Grep"])") == "Read(./**)");
  // --tools still names each granted tool.
  auto const args = contract::argv("/c", *contract::validate_input(input_text(R"("tools":["Read","Write"])"), all));
  CHECK(std::ranges::find(args, "Read,Write") != args.end());
}

// A sandbox binds only the commands of a call; the Edit and Write tools write from Claude Code's own process. The worktree's
// `.git` file names the repository a later `git status` of the owner's finds, so a call that can edit files may not edit it.
TEST_CASE("A call that can edit files may not edit the worktree's .git, whatever else it may do", "[host][agent_contract]") {
  auto const all    = *contract::validate_limits(limits_with("tools", R"(["Read","Grep","Glob","Edit","Write"])"));
  auto const denied = [&](std::string_view tools) {
    auto const call = contract::validate_input(input_text(std::format(R"("tools":{})", tools)), all);
    REQUIRE(call.has_value());
    auto const args  = contract::argv("/c", *call);
    auto const found = std::ranges::find(args, "--disallowedTools");
    return found == args.end() || found + 1 == args.end() ? std::string{} : *(found + 1);
  };
  CHECK(denied(R"(["Read","Edit"])") == "Edit(./.git),Edit(./.git/**)");
  CHECK(denied(R"(["Write"])") == "Edit(./.git),Edit(./.git/**)");
  CHECK(denied(R"(["Read","Grep","Glob"])").empty());
}

TEST_CASE("A value that starts with a dash stays one argv element", "[host][agent_contract]") {
  auto const call = *contract::validate_input(
      R"({"vendor":"claude","prompt":"--dangerously-skip-permissions --model x","model":"haiku","effort":"low","max_budget_usd":1,"deadline_ms":5000,"system":"--allowedTools Bash","schema":{"-x":"--y"}})",
      granted());
  auto const args = contract::argv("/c", call);
  CHECK(args.back() == "--dangerously-skip-permissions --model x");
  CHECK(args[args.size() - 2] == "--");
  CHECK(std::ranges::count(args, "--") == 1);
  CHECK(std::ranges::find(args, "--append-system-prompt=--allowedTools Bash") != args.end());
  CHECK(std::ranges::find(args, R"(--json-schema={"-x":"--y"})") != args.end());
  CHECK(std::ranges::none_of(args, [](std::string const& item) { return item == "--allowedTools Bash" || item == "Bash"; }));
  // A prompt of exactly "--" is the last element and cannot end the options early.
  auto const dashes = contract::argv(
      "/c", *contract::validate_input(
                R"({"vendor":"claude","prompt":"--","model":"haiku","effort":"low","max_budget_usd":1,"deadline_ms":5000})",
                granted()));
  CHECK(dashes[dashes.size() - 2] == "--");
  CHECK(dashes.back() == "--");
}

TEST_CASE("The budget is written in plain decimal", "[host][agent_contract]") {
  auto budget = [](std::string_view text) {
    auto const call = *contract::validate_input(
        std::format(R"({{"vendor":"claude","prompt":"x","model":"haiku","effort":"low","max_budget_usd":{},"deadline_ms":5000}})",
                    text),
        granted());
    auto const args = contract::argv("/c", call);
    return *std::next(std::ranges::find(args, "--max-budget-usd"));
  };
  CHECK(budget("2") == "2");
  CHECK(budget("2.0") == "2");
  CHECK(budget("0.25") == "0.25");
  CHECK(budget("1e-4") == "0.0001");
  CHECK(budget("0.0001") == "0.0001");
}

TEST_CASE("A plain success completes with its answer and metadata", "[host][agent_contract]") {
  auto const parsed = contract::parse(probe_text, false, 0);
  CHECK(parsed.outcome_ == outcome::completed);
  CHECK(parsed.answer_ == "ok");
  CHECK_FALSE(parsed.structured_);
  CHECK(parsed.model_ == "claude-haiku-5-5");
  CHECK(parsed.session_id_ == "574c9248-0f78-4d4b-9d69-9a4b859c6305");
  CHECK(parsed.num_turns_ == 1);
  CHECK(parsed.duration_ms_ == 1015);
  REQUIRE(parsed.usage_);
  CHECK(parsed.usage_->input_tokens_ == 2);
  CHECK(parsed.usage_->output_tokens_ == 4);
  CHECK(parsed.usage_->cache_read_tokens_ == 11'990);
  CHECK(parsed.usage_->cache_write_tokens_ == 19'187);
  CHECK(parsed.cost_usd_ == 0.0039595);
  CHECK(parsed.permission_denials_.empty());
  CHECK(parsed.exit_code_ == 0);
  CHECK(contract::parse(probe_text, false).outcome_ == outcome::completed);
}

TEST_CASE("A schema answer comes from structured_output, not the result text", "[host][agent_contract]") {
  auto const parsed = contract::parse(probe_structured, true, 0);
  CHECK(parsed.outcome_ == outcome::completed);
  CHECK(parsed.structured_ == R"({"ok":true})");
  CHECK_FALSE(parsed.answer_); // stop_reason tool_use is ignored, and the result text is not copied
  CHECK(parsed.num_turns_ == 2);
  // Without a schema, the same stdout is read as text.
  auto const text = contract::parse(probe_structured, false, 0);
  CHECK(text.outcome_ == outcome::completed);
  CHECK(text.answer_ == R"({"ok":true})");
  CHECK_FALSE(text.structured_);
  // Nested and empty values survive unchanged.
  auto const nested = contract::parse(
      envelope("success", false, "[]", R"("result":"x","structured_output":{"a":{},"b":[],"c":[1,{"d":null}],"e":"é"})"), true,
      0);
  CHECK(nested.structured_ == R"({"a":{},"b":[],"c":[1,{"d":null}],"e":"é"})");
  CHECK(contract::parse(envelope("success", false, "[]", R"("result":"x","structured_output":{})"), true, 0).structured_ == "{}");
}

TEST_CASE("A result never carries credential_expires_at, raw stdout or the schema-run text", "[host][agent_contract]") {
  for (auto const [bytes, schema] :
       {std::pair{std::string_view{probe_text}, false}, std::pair{std::string_view{probe_structured}, true}}) {
    auto parsed       = contract::parse(bytes, schema, 0);
    parsed.workspace_ = contract::workspace_info{"/w/00000000-0000-0000-0000-000000000000", std::string(40, 'a')};
    auto const text   = contract::to_json(parsed);
    REQUIRE(text);
    CHECK(text->find("credential_expires_at") == std::string::npos);
    CHECK(text->find("2026-12-13") == std::string::npos);
    CHECK(text->find("service_tier") == std::string::npos);
    CHECK(text->find("uuid") == std::string::npos);
    CHECK(text->find("stop_reason") == std::string::npos);
  }
  // Under a schema the result text, which repeats the structured answer, is not copied.
  auto const structured = contract::to_json(
      contract::parse(envelope("success", false, "[]", R"("result":"SECRET-TEXT","structured_output":{"k":1})"), true, 0));
  REQUIRE(structured);
  CHECK(structured->find("SECRET-TEXT") == std::string::npos);
  CHECK(structured->find(R"("structured":{"k":1})") != std::string::npos);
  CHECK(structured->find("answer") == std::string::npos);
}

TEST_CASE("The outcome follows the contract's precedence", "[host][agent_contract]") {
  auto outcome_of = [](std::string_view bytes, bool schema = false, std::optional<int> exit = 0) {
    return contract::parse(bytes, schema, exit).outcome_;
  };
  auto const denial = R"([{"tool_name":"Bash","tool_use_id":"t","tool_input":{"command":"ls"}}])";

  // 1. output_limit before everything.
  CHECK(outcome_of(std::string(1'048'577, ' ')) == outcome::output_limit);
  CHECK(outcome_of(std::string(1'048'576, ' ')) == outcome::invalid_stdout);
  CHECK(contract::parse(std::string(1'048'577, 'x'), false, 1).exit_code_ == 1);
  // 2. invalid_stdout.
  for (auto const bad : {"", "garbage", "[]", "{", R"({"type":"result"})", R"({"type":"system","subtype":"init"})",
                         R"({"type":"result","subtype":"success","is_error":false})",
                         R"({"type":"result","subtype":"success","permission_denials":[]})",
                         R"({"type":"result","subtype":"success","is_error":"no","permission_denials":[]})",
                         R"({"type":"result","subtype":"error_unknown","is_error":true,"permission_denials":[]})",
                         R"({"type":"result","subtype":"success","is_error":false,"permission_denials":{}})"}) {
    CAPTURE(bad);
    CHECK(outcome_of(bad) == outcome::invalid_stdout);
  }
  CHECK(outcome_of(std::string{probe_text} + "\n" + probe_text) == outcome::invalid_stdout);
  CHECK(outcome_of(std::string{probe_text} + " trailing") == outcome::invalid_stdout);
  CHECK(outcome_of(envelope("success", false, "[]", R"("is_error":true,"result":"x")")) ==
        outcome::invalid_stdout);                                                     // repeated key
  CHECK(outcome_of(envelope("success", false, "[]", "")) == outcome::invalid_stdout); // success without a result text
  CHECK(outcome_of(envelope("success", false, "[]", R"("result":5)")) == outcome::invalid_stdout);
  // 3. blocked beats every later outcome.
  CHECK(outcome_of(envelope("success", false, denial, R"("result":"x")")) == outcome::blocked);
  CHECK(outcome_of(envelope("success", true, denial, R"("result":"x")"), true, 1) == outcome::blocked);
  CHECK(outcome_of(envelope("error_max_turns", true, denial, ""), false, 1) == outcome::blocked);
  CHECK(outcome_of(envelope("error_max_structured_output_retries", true, denial, ""), true, 1) == outcome::blocked);
  // 4. schema_unmet beats vendor_failed and nonzero_exit.
  CHECK(outcome_of(envelope("error_max_structured_output_retries", true, "[]", ""), true, 1) == outcome::schema_unmet);
  CHECK(outcome_of(envelope("error_max_structured_output_retries", false, "[]", ""), false, 0) == outcome::schema_unmet);
  CHECK(outcome_of(envelope("success", false, "[]", R"("result":"{}")"), true, 0) == outcome::schema_unmet);
  CHECK(outcome_of(envelope("success", false, "[]", R"("result":"{}","structured_output":null)"), true, 0) ==
        outcome::schema_unmet);
  CHECK(outcome_of(envelope("success", false, "[]", R"("result":"{}","structured_output":[1])"), true, 0) ==
        outcome::schema_unmet);
  CHECK(outcome_of(envelope("success", false, "[]", R"("result":"{}","structured_output":"x")"), true, 1) ==
        outcome::schema_unmet);
  // A vendor failure under a schema keeps its own outcome, because it has no structured answer to miss.
  CHECK(outcome_of(envelope("error_max_budget_usd", true, "[]", ""), true, 1) == outcome::vendor_failed);
  CHECK(outcome_of(envelope("success", true, "[]", R"("result":"API error")"), true, 1) == outcome::vendor_failed);
  // 5. vendor_failed.
  CHECK(outcome_of(envelope("success", true, "[]", R"("result":"API error")"), false, 1) == outcome::vendor_failed);
  CHECK(outcome_of(envelope("success", true, "[]", R"("result":"API error")"), false, 0) == outcome::vendor_failed);
  CHECK(outcome_of(envelope("error_during_execution", true, "[]", ""), false, 1) == outcome::vendor_failed);
  CHECK(outcome_of(envelope("error_max_turns", true, "[]", ""), false, 1) == outcome::vendor_failed);
  CHECK(outcome_of(envelope("error_max_budget_usd", true, "[]", ""), false, 1) == outcome::vendor_failed);
  CHECK(outcome_of(envelope("error_max_budget_usd", false, "[]", ""), false, 0) == outcome::vendor_failed);
  // 6. nonzero_exit only when nothing above applies.
  CHECK(outcome_of(probe_text, false, 1) == outcome::nonzero_exit);
  CHECK(outcome_of(probe_text, false, -9) == outcome::nonzero_exit);
  CHECK(outcome_of(probe_structured, true, 2) == outcome::nonzero_exit);
  CHECK(outcome_of(probe_text, false, std::nullopt) == outcome::completed);
  // 7. answer_limit, with no answer.
  auto const big   = envelope("success", false, "[]", std::format(R"("result":"{}")", std::string(65'537, 'a')));
  auto const limit = contract::parse(big, false, 0);
  CHECK(limit.outcome_ == outcome::answer_limit);
  CHECK_FALSE(limit.answer_);
  CHECK(contract::parse(big, false, 1).outcome_ == outcome::nonzero_exit);
  auto const edge =
      contract::parse(envelope("success", false, "[]", std::format(R"("result":"{}")", std::string(65'536, 'a'))), false, 0);
  CHECK(edge.outcome_ == outcome::completed);
  CHECK(edge.answer_->size() == 65'536);
  // {"k":"<n>"} is n + 8 bytes.
  auto structured = [](std::size_t n) {
    return contract::parse(
        envelope("success", false, "[]", std::format(R"("result":"x","structured_output":{{"k":"{}"}})", std::string(n, 'a'))),
        true, 0);
  };
  CHECK(structured(65'528).outcome_ == outcome::completed);
  CHECK(structured(65'529).outcome_ == outcome::answer_limit);
  CHECK_FALSE(structured(65'529).structured_);
}

TEST_CASE("A permission denial keeps its tool's target, cut at 512 bytes, and never its content", "[host][agent_contract]") {
  auto const long_path = "/" + std::string(600, 'p');
  auto const denials =
      std::format(R"([{{"tool_name":"Write","tool_input":{{"file_path":"/tmp/x.txt","content":"FILE-CONTENT"}}}},)"
                  R"({{"tool_name":"Grep","tool_input":{{"pattern":"TODO","path":"src"}}}},)"
                  R"({{"tool_name":"Glob","tool_input":{{"pattern":"**/*.md"}}}},)"
                  R"({{"tool_name":"Edit","tool_input":{{"file_path":"{}","old_string":"OLD-TEXT","new_string":"NEW-TEXT"}}}},)"
                  R"({{"tool_name":"WebFetch","tool_input":{{"url":"https://example.com","prompt":"PROMPT-TEXT"}}}}])",
                  long_path);
  auto parsed = contract::parse(envelope("success", false, denials, R"("result":"x")"), false, 0);
  CHECK(parsed.outcome_ == outcome::blocked);
  // Version 1's result keeps its names alone; version 2's names each target.
  CHECK(contract::to_json(parsed)->find("target") == std::string::npos);
  parsed.contract_ = 2;
  auto const text  = *contract::to_json(parsed);
  CHECK(text.find(R"({"tool_name":"Write","target":"/tmp/x.txt"})") != std::string::npos);
  CHECK(text.find(R"({"tool_name":"Grep","target":"TODO in src"})") != std::string::npos);
  CHECK(text.find(R"({"tool_name":"Glob","target":"**/*.md"})") != std::string::npos);
  CHECK(text.find(std::format(R"({{"tool_name":"Edit","target":"{}"}})", long_path.substr(0, 512))) != std::string::npos);
  CHECK(text.find(R"({"tool_name":"WebFetch"})") != std::string::npos);
  for (auto const* content : {"FILE-CONTENT", "OLD-TEXT", "NEW-TEXT", "PROMPT-TEXT", "example.com"}) {
    CHECK(text.find(content) == std::string::npos);
  }
}

// A blocked call still carries the answer the vendor gave after the refusal, so a workflow that goes on after a refused
// tool use, as Claude Code does, has it; a blocked call that did not end in an answer carries none.
TEST_CASE("A blocked call keeps the vendor's answer when the vendor gave one", "[host][agent_contract]") {
  auto const denial = R"([{"tool_name":"Write","tool_input":{"file_path":"/tmp/x.txt","content":"c"}}])";
  auto const text   = contract::parse(envelope("success", false, denial, R"("result":"done without it")"), false, 0);
  CHECK(text.outcome_ == outcome::blocked);
  REQUIRE(text.answer_);
  CHECK(*text.answer_ == "done without it");
  CHECK(contract::to_json(text)->contains(R"("answer":"done without it")"));

  auto const structured =
      contract::parse(envelope("success", false, denial, R"("result":"x","structured_output":{"k":"v"})"), true, 0);
  CHECK(structured.outcome_ == outcome::blocked);
  REQUIRE(structured.structured_);
  CHECK(*structured.structured_ == R"({"k":"v"})");

  for (auto const& bytes :
       {envelope("error_max_turns", true, denial, ""), envelope("success", true, denial, R"("result":"API error")"),
        envelope("success", false, denial, std::format(R"("result":"{}")", std::string(65'537, 'a')))}) {
    auto const parsed = contract::parse(bytes, false, 0);
    CHECK(parsed.outcome_ == outcome::blocked);
    CHECK_FALSE(parsed.answer_);
  }
  // A nonzero exit after the answer keeps the outcome and drops the answer.
  CHECK_FALSE(contract::parse(envelope("success", false, denial, R"("result":"x")"), false, 1).answer_);
}

TEST_CASE("Permission denials are bounded names", "[host][agent_contract]") {
  auto denials = std::string{"["};
  for (auto i = 0; i < 40; ++i) {
    denials += std::format("{}{{\"tool_name\":\"Tool{}\",\"tool_input\":{{\"secret\":\"x\"}}}}", i == 0 ? "" : ",", i);
  }
  denials += "]";
  auto const many = contract::parse(envelope("success", false, denials, R"("result":"x")"), false, 0);
  CHECK(many.outcome_ == outcome::blocked);
  REQUIRE(many.permission_denials_.size() == 32);
  CHECK(many.permission_denials_.front().tool_ == "Tool0");
  CHECK(many.permission_denials_.back().tool_ == "Tool31");

  auto const odd = contract::parse(envelope("success", false,
                                            R"([{"tool_name":"has space\nand newline"},"text",{"no_name":1},{"tool_name":5}])",
                                            R"("result":"x")"),
                                   false, 0);
  CHECK(odd.outcome_ == outcome::blocked);
  CHECK(denied_tools(odd.permission_denials_) == std::vector<std::string>(4, "unknown"));
  auto const text = *contract::to_json(odd);
  CHECK(text.find("secret") == std::string::npos);
  CHECK(text.find(R"("permission_denials":[{"tool_name":"unknown"},)") != std::string::npos);
}

TEST_CASE("Metadata is copied only when it is well formed", "[host][agent_contract]") {
  auto const bare = contract::parse(
      R"({"type":"result","subtype":"success","is_error":false,"permission_denials":[],"result":"x","modelUsage":{"a":{},"b":{}},"num_turns":-1,"duration_ms":1.5,"total_cost_usd":-1,"usage":{"input_tokens":"2","output_tokens":-3}})",
      false, 0);
  CHECK(bare.outcome_ == outcome::completed);
  CHECK_FALSE(bare.session_id_);
  CHECK_FALSE(bare.model_); // two models: none is named
  CHECK_FALSE(bare.num_turns_);
  CHECK_FALSE(bare.duration_ms_);
  CHECK_FALSE(bare.cost_usd_);
  CHECK_FALSE(bare.usage_);
}

TEST_CASE("A result is encoded in the canonical order within 96 KiB", "[host][agent_contract]") {
  auto parsed       = contract::parse(probe_text, false, 0);
  parsed.workspace_ = contract::workspace_info{"/w/id", std::string(40, 'b')};
  parsed.recording_ = contract::recording_info{"/e/run/act.cast", std::string(64, 'c')};
  auto const text   = contract::to_json(parsed);
  REQUIRE(text);
  CHECK(
      *text ==
      R"({"outcome":"completed","vendor":"claude","implementation":"agent.run/claude-headless@1","workspace":{"path":"/w/id","base_commit":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"},"answer":"ok","model":"claude-haiku-5-5","session_id":"574c9248-0f78-4d4b-9d69-9a4b859c6305","num_turns":1,"duration_ms":1015,"usage":{"input_tokens":2,"output_tokens":4,"cache_read_tokens":11990,"cache_write_tokens":19187},"cost_usd":0.0039595,"permission_denials":[],"exit_code":0,"recording":"/e/run/act.cast","recording_sha256":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"})");
  CHECK(json::document::parse(*text));

  auto launch     = contract::result{};
  launch.outcome_ = outcome::launch_failure;
  launch.reason_  = contract::launch_reason::claude_not_found;
  CHECK(
      *contract::to_json(launch) ==
      R"({"outcome":"launch_failure","vendor":"claude","implementation":"agent.run/claude-headless@1","permission_denials":[],"reason":"claude_not_found"})");
  for (auto const reason : {contract::launch_reason::profile_unavailable, contract::launch_reason::claude_version,
                            contract::launch_reason::worktree_failed, contract::launch_reason::worktree_mismatch}) {
    CHECK_FALSE(contract::name(reason).empty());
  }
  CHECK(contract::name(outcome::timed_out) == "timed_out");
  CHECK(contract::name(outcome::cancelled) == "cancelled");
  CHECK(contract::name(outcome::evidence_failure) == "evidence_failure");
}

TEST_CASE("An answer whose escaping exceeds the result bound becomes answer_limit", "[host][agent_contract]") {
  // 65,536 control characters are within the answer bound but encode to six bytes each.
  auto answer     = contract::result{};
  answer.outcome_ = outcome::completed;
  answer.answer_  = std::string(65'536, '\x01');
  auto const text = contract::to_json(answer);
  REQUIRE(text);
  CHECK(text->size() <= contract::max_result_bytes);
  CHECK(text->find(R"("outcome":"answer_limit")") != std::string::npos);
  CHECK(text->find("answer\"") == std::string::npos);

  // An ordinary maximum answer fits.
  auto fits     = contract::result{};
  fits.outcome_ = outcome::completed;
  fits.answer_  = std::string(65'536, 'a');
  CHECK(contract::to_json(fits)->size() <= contract::max_result_bytes);
}

TEST_CASE("a live tool use's target: a command's program, a file's path, never more than 512 bytes", "[agent_contract]") {
  using centurion::capabilities::session_stdout::claude_tool_fields;
  CHECK(contract::live_target("Bash", {}, std::string{"make"}) == "make");
  CHECK(contract::live_target("read_file", claude_tool_fields{.path_ = "src/main.c"}, std::nullopt) == "src/main.c");
  CHECK(contract::live_target("Read", claude_tool_fields{.file_path_ = "a.txt"}, std::nullopt) == "a.txt");
  CHECK_FALSE(contract::live_target("read_file", {}, std::nullopt).has_value());
  CHECK_FALSE(contract::live_target("Bash", {}, std::string{"bad\0x", 4}).has_value());
  auto const longer = contract::live_target("read_file", claude_tool_fields{.path_ = std::string(600, 'p')}, std::nullopt);
  REQUIRE(longer.has_value());
  CHECK(longer->size() <= 512);
}

TEST_CASE("a refusal is named by what it refused, and the name is closed", "[agent_contract][refusal]") {
  // Reasons the validation gives for real inputs.
  CHECK(contract::refusal_of(reason(
            R"({"vendor":"claude","prompt":"hello","model":"opus","effort":"low","max_budget_usd":0.5,"deadline_ms":600000})")) ==
        "model");
  CHECK(
      contract::refusal_of(reason(
          R"({"vendor":"claude","prompt":"hello","model":"haiku","effort":"max","max_budget_usd":0.5,"deadline_ms":600000})")) ==
      "effort");
  CHECK(contract::refusal_of(reason(
            R"({"vendor":"claude","prompt":"hello","model":"haiku","effort":"low","max_budget_usd":9,"deadline_ms":600000})")) ==
        "budget");
  CHECK(contract::refusal_of(reason(
            R"({"vendor":"claude","prompt":"hello","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":1})")) ==
        "deadline");
  CHECK(
      contract::refusal_of(reason(
          R"({"vendor":"claude","prompt":"hello","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":600000,"tools":["Write"]})")) ==
      "tools");
  CHECK(
      contract::refusal_of(reason(
          R"({"vendor":"claude","prompt":"hello","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":600000,"surprise":1})")) ==
      "other");
  // Reasons the runner and the capability give.
  CHECK(contract::refusal_of("vendor must be claude or codex and granted") == "vendor");
  CHECK(contract::refusal_of("model is not granted for the vendor") == "model");
  CHECK(contract::refusal_of("effort is not granted for the vendor") == "effort");
  CHECK(contract::refusal_of("a tool is not granted") == "tools");
  CHECK(contract::refusal_of("Edit or Write on codex needs the grant's commands.codex") == "tools");
  CHECK(contract::refusal_of("max_budget_usd is refused for codex, which has no budget") == "budget");
  CHECK(contract::refusal_of("deadline_ms must be an integer from 1000 to the grant's max_deadline_ms") == "deadline");
  CHECK(contract::refusal_of("commands are not granted for the vendor") == "commands");
  CHECK(contract::refusal_of("isolation needs a version 3 grant whose isolated_worktrees is above 0") == "isolated_worktrees");
  CHECK(contract::refusal_of("the run's isolated worktrees are used: 2 of 2") == "isolated_worktrees");
  CHECK(contract::refusal_of("the run's Codex token ceiling is reached: 9 of 8 tokens used") == "run_tokens");
  CHECK(contract::refusal_of("a read directory must be an existing directory") == "read_dirs");
  CHECK(contract::refusal_of("prompt must be 1 to 65536 bytes of UTF-8 without NUL") == "other");
  CHECK(contract::refusal_of("") == "other");
}
