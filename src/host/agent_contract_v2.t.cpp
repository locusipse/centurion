// Exercises version 2 of the agent activity's contract (ADR-0106 sections 1 to 4, ADR-0107 sections 2, 3 and 6) and
// pins version 1's schemas: proposal 0017's checks C1 and the schema part of C9, and decision D14 (a).
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.host.agent_contract;

namespace {

namespace contract = centurion::host::agent_contract;
namespace json     = centurion::engine::json;

// Version 1's limits, as a bundle installed before version 2 wrote them.
constexpr auto v1_limits =
    R"({"repository":"/work/repo","vendors":["claude"],"models":["haiku","sonnet"],"efforts":["low","high"],"tools":["Read","Grep","Glob","Edit"],"max_budget_usd":2,"max_deadline_ms":1200000})";

// ADR-0106 section 4's example, with commands for both vendors and a Codex token ceiling.
constexpr auto v2_limits =
    R"({"repository":"/work/repo","vendors":["claude","codex"],"models":{"claude":["sonnet","haiku"],"codex":["gpt-6.2-astra"]},"efforts":{"claude":["low","medium"],"codex":["high"]},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":5,"max_deadline_ms":1200000,"commands":{"claude":{"prefixes":[["make","test"],["git","diff"]],"max_command_ms":600000},"codex":{"any_in_sandbox":true}},"max_run_tokens":{"codex":2000000}})";

// Replaces (or, with an empty value, removes) one top-level member of @p base.
auto with(std::string_view base, std::string_view key, std::string_view value) -> std::string {
  auto const document = json::document::parse(base);
  auto       w        = json::writer{};
  w.begin_object();
  auto seen = false;
  for (auto const entry : *document->root().get_object()) {
    if (entry.key_ == key) {
      seen = true;
      if (value.empty()) {
        continue;
      }
      w.key(entry.key_).value(json::document::parse(value)->root());
    } else {
      w.key(entry.key_).value(entry.value_);
    }
  }
  if (!seen && !value.empty()) {
    w.key(key).value(json::document::parse(value)->root());
  }
  return *w.end_object().finish();
}

auto both() -> contract::limits {
  return *contract::validate_limits(v2_limits);
}

constexpr auto claude_call =
    R"({"contract":2,"vendor":"claude","prompt":"build it","model":"sonnet","effort":"low","max_budget_usd":1,"deadline_ms":600000})";
constexpr auto codex_call =
    R"({"contract":2,"vendor":"codex","prompt":"review it","model":"gpt-6.2-astra","effort":"high","deadline_ms":600000})";

auto reason(std::string_view input, contract::limits const& granted) -> std::string {
  auto const checked = contract::validate_input(input, granted);
  return checked ? std::string{} : checked.error();
}

auto digest(std::string_view text) -> std::string {
  return centurion::engine::crypto::sha256_hex(text);
}

} // namespace

TEST_CASE("Version 1's schemas and digests are unchanged by version 2", "[host][agent_contract][v2]") {
  // Pinned from origin/main before version 2 (centurion db258745): installed definitions were frozen against these.
  CHECK(contract::input_schema_sha256() == "7130b72506291c86099f531f6b7d9559b009a5ebc00787a80e0b6147f741d670");
  CHECK(contract::result_schema_sha256() == "4f965f5feb692ec5ec9042bbca5b4ab85750af4dab3031f78b8d2575bcb7b8a7");
  CHECK(contract::limits_schema_sha256() == "240dcae1767699a2580f2b1c531188b273deb1db96884df27b9acc9d2d1b86fd");
  CHECK(contract::implementation == "agent.run/claude-headless@1");
}

TEST_CASE("Version 2's schemas are canonical, distinct and stable", "[host][agent_contract][v2]") {
  for (auto const schema :
       {contract::input_schema_v2_json(), contract::result_schema_v2_json(), contract::limits_schema_v2_json()}) {
    auto const document = json::document::parse(schema);
    REQUIRE(document);
    CHECK(*json::minify(document->root()) == schema);
  }
  for (auto const& schema : {contract::capability_input_schema_json(), contract::capability_result_schema_json(),
                             contract::capability_limits_schema_json()}) {
    auto const document = json::document::parse(schema);
    REQUIRE(document);
    CHECK(*json::minify(document->root()) == schema);
  }
  CHECK(contract::input_schema_v2_sha256() == digest(contract::input_schema_v2_json()));
  CHECK(contract::input_schema_v2_sha256() != contract::input_schema_sha256());
  CHECK(contract::result_schema_v2_sha256() != contract::result_schema_sha256());
  CHECK(contract::limits_schema_v2_sha256() != contract::limits_schema_sha256());
  // The caller never writes `contract`; the capability's version 2 branch requires it.
  CHECK(contract::input_schema_v2_json().find("contract") == std::string_view::npos);
  CHECK(contract::capability_input_schema_json().find(R"("required":["contract","vendor")") != std::string::npos);
  CHECK(contract::capability_input_schema_json().find(contract::input_schema_json()) != std::string::npos);
  CHECK(contract::capability_version == 2);
  CHECK(contract::claude_implementation_v2 == "agent.run/claude-headless@2");
  CHECK(contract::codex_implementation == "agent.run/codex-exec@1");
}

TEST_CASE("A version 1 grant is accepted and normalized to version 2's shape", "[host][agent_contract][v2]") {
  auto const granted = contract::validate_limits(v1_limits);
  REQUIRE(granted);
  CHECK(granted->shape_ == 1);
  CHECK(granted->vendors_ == std::vector<std::string>{"claude"});
  CHECK(granted->models_ == contract::vendor_lists{{"claude", {"haiku", "sonnet"}}});
  CHECK(granted->efforts_ == contract::vendor_lists{{"claude", {"low", "high"}}});
  CHECK(granted->max_budget_usd_ == 2.0);
  CHECK_FALSE(granted->claude_commands_);
  CHECK_FALSE(granted->codex_commands_);
  CHECK_FALSE(granted->codex_max_run_tokens_);
}

TEST_CASE("A version 2 grant with both vendors is accepted", "[host][agent_contract][v2]") {
  auto const granted = contract::validate_limits(v2_limits);
  REQUIRE(granted);
  CHECK(granted->shape_ == 2);
  CHECK(granted->vendors_ == std::vector<std::string>{"claude", "codex"});
  CHECK(contract::for_vendor(granted->models_, "claude") == std::vector<std::string>{"sonnet", "haiku"});
  CHECK(contract::for_vendor(granted->models_, "codex") == std::vector<std::string>{"gpt-6.2-astra"});
  CHECK(contract::for_vendor(granted->efforts_, "codex") == std::vector<std::string>{"high"});
  CHECK(granted->max_budget_usd_ == 5.0);
  REQUIRE(granted->claude_commands_);
  CHECK(granted->claude_commands_->prefixes_ == std::vector<std::vector<std::string>>{{"make", "test"}, {"git", "diff"}});
  CHECK(granted->claude_commands_->max_command_ms_ == 600'000);
  CHECK(granted->codex_commands_);
  CHECK(granted->codex_max_run_tokens_ == 2'000'000);

  // Codex alone: no budget, no Claude keys.
  auto const codex_only = contract::validate_limits(
      R"({"repository":"/work/repo","vendors":["codex"],"models":{"codex":["gpt-6.2-astra"]},"efforts":{"codex":["high"]},"tools":["Read"],"max_deadline_ms":60000})");
  REQUIRE(codex_only);
  CHECK_FALSE(codex_only->max_budget_usd_);
  // Optional parts may be left out, and a prefix without a timeout is allowed.
  CHECK(contract::validate_limits(with(v2_limits, "max_run_tokens", "")));
  CHECK(contract::validate_limits(with(v2_limits, "commands", R"({"claude":{"prefixes":[["make","test"]]}})")));
  CHECK(contract::validate_limits(with(v2_limits, "commands", "")));
}

TEST_CASE("A version 2 grant is refused for each rule of C1", "[host][agent_contract][v2]") {
  // A flat models list next to two vendors, or with any version 2 key, is version 1's shape and refused by its rules.
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "models", R"(["sonnet","gpt-6.2-astra"])")));
  CHECK_FALSE(contract::validate_limits(with(v1_limits, "commands", R"({"claude":{"prefixes":[["make"]]}})")));
  CHECK_FALSE(contract::validate_limits(with(v1_limits, "vendors", R"(["claude","codex"])")));
  // Efforts flat while models are keyed.
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "efforts", R"(["low"])")));
  // Models or efforts keyed by a vendor not granted, or missing one that is.
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "models", R"({"claude":["sonnet"]})")));
  CHECK_FALSE(contract::validate_limits(
      with(with(v2_limits, "vendors", R"(["claude"])"), "models", R"({"claude":["sonnet"],"codex":["gpt-6.2-astra"]})")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "models", R"({"claude":["sonnet"],"codex":[]})")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "vendors", R"(["claude","codex","claude"])")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "vendors", R"(["gemini"])")));
  // A commands entry for a vendor not granted.
  auto const claude_only = with(with(with(with(v2_limits, "vendors", R"(["claude"])"), "models", R"({"claude":["sonnet"]})"),
                                     "efforts", R"({"claude":["low"]})"),
                                "max_run_tokens", "");
  CHECK(contract::validate_limits(with(claude_only, "commands", R"({"claude":{"prefixes":[["make","test"]]}})")));
  CHECK_FALSE(contract::validate_limits(claude_only)); // its commands still name codex
  // max_budget_usd without claude; and without it when claude is granted.
  auto const codex_only = std::string{
      R"({"repository":"/work/repo","vendors":["codex"],"models":{"codex":["m"]},"efforts":{"codex":["high"]},"tools":["Read"],"max_deadline_ms":60000})"};
  CHECK_FALSE(contract::validate_limits(with(codex_only, "max_budget_usd", "1")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "max_budget_usd", "")));
  // A prefix token with a space or `;`, a glob, an empty token or prefix, too many tokens or prefixes.
  for (auto const prefixes : {R"([["make test"]])", R"([["make;rm"]])", R"([["make","*"]])", R"([["make",""]])", R"([[]])",
                              R"([])", R"([["a","b","c","d","e","f","g","h","i"]])", R"j([["make","$(x)"]])j", R"([[1]])"}) {
    CAPTURE(prefixes);
    CHECK_FALSE(
        contract::validate_limits(with(v2_limits, "commands", std::format(R"({{"claude":{{"prefixes":{}}}}})", prefixes))));
  }
  auto many = std::string{"["};
  for (auto i = 0; i < 33; ++i) {
    many += std::format("{}[\"p{}\"]", i == 0 ? "" : ",", i);
  }
  many += "]";
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "commands", std::format(R"({{"claude":{{"prefixes":{}}}}})", many))));
  CHECK(contract::validate_limits(
      with(v2_limits, "commands", std::format(R"({{"claude":{{"prefixes":[["{}"]]}}}})", std::string(128, 'a')))));
  CHECK_FALSE(contract::validate_limits(
      with(v2_limits, "commands", std::format(R"({{"claude":{{"prefixes":[["{}"]]}}}})", std::string(129, 'a')))));
  // Each vendor's own form only: any_in_sandbox for Claude, prefixes for Codex, any_in_sandbox false.
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "commands", R"({"claude":{"any_in_sandbox":true}})")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "commands", R"({"codex":{"prefixes":[["make","test"]]}})")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "commands", R"({"codex":{"any_in_sandbox":false}})")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "commands", R"({})")));
  // The per-command timeout's bounds.
  CHECK_FALSE(
      contract::validate_limits(with(v2_limits, "commands", R"({"claude":{"prefixes":[["make"]],"max_command_ms":999}})")));
  CHECK_FALSE(
      contract::validate_limits(with(v2_limits, "commands", R"({"claude":{"prefixes":[["make"]],"max_command_ms":1500001}})")));
  // There is no network key, or any other.
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "network", "true")));
  // The token ceiling: Codex only, with Codex granted, within its bounds.
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "max_run_tokens", R"({"claude":5})")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "max_run_tokens", R"({"codex":0})")));
  CHECK_FALSE(contract::validate_limits(with(v2_limits, "max_run_tokens", R"({"codex":1000000001})")));
  CHECK_FALSE(contract::validate_limits(with(with(claude_only, "commands", ""), "max_run_tokens", R"({"codex":5})")));
}

TEST_CASE("A version 2 call is checked against its vendor's grant", "[host][agent_contract][v2]") {
  auto const claude = contract::validate_input(claude_call, both());
  REQUIRE(claude);
  CHECK(claude->contract_ == 2);
  CHECK(claude->vendor_ == "claude");
  CHECK_FALSE(claude->commands_);
  CHECK(claude->tools_ == std::vector<std::string>{"Read", "Grep", "Glob"});
  auto const codex = contract::validate_input(codex_call, both());
  REQUIRE(codex);
  CHECK(codex->vendor_ == "codex");
  CHECK(codex->max_budget_usd_ == 0.0);

  // A model or effort granted only for the other vendor.
  CHECK(reason(with(codex_call, "model", R"("sonnet")"), both()) == "model is not granted for the vendor");
  CHECK(reason(with(claude_call, "model", R"("gpt-6.2-astra")"), both()) == "model is not granted for the vendor");
  CHECK(reason(with(codex_call, "effort", R"("low")"), both()) == "effort is not granted for the vendor");
  // max_budget_usd on a Codex call; none on a Claude call.
  CHECK(reason(with(codex_call, "max_budget_usd", "1"), both()) == "max_budget_usd is refused for codex, which has no budget");
  CHECK_FALSE(reason(with(claude_call, "max_budget_usd", ""), both()).empty());
  CHECK_FALSE(reason(with(claude_call, "max_budget_usd", "6"), both()).empty());
  // A vendor the grant does not name.
  auto const claude_only = *contract::validate_limits(v1_limits);
  CHECK(reason(with(codex_call, "model", R"("haiku")"), claude_only) == "vendor must be claude or codex and granted");
  CHECK_FALSE(reason(with(claude_call, "vendor", R"("gemini")"), both()).empty());
  // The contract key is 2 or nothing, and the input stays closed.
  CHECK(reason(with(claude_call, "contract", "1"), both()) == "contract must be 2");
  CHECK(reason(with(claude_call, "contract", "3"), both()) == "contract must be 2");
  CHECK(reason(with(claude_call, "contract", R"("2")"), both()) == "contract must be 2");
  CHECK(reason(with(claude_call, "extra", "1"), both()) == "input has an unknown field");
  CHECK(reason(with(claude_call, "tools", R"(["Bash"])"), both()) ==
        "tools must be 1 to 5 unique tools from Read, Grep, Glob, Edit and Write");
}

TEST_CASE("A version 2 call asks for commands only under its vendor's commands grant", "[host][agent_contract][v2]") {
  auto const ok = contract::validate_input(with(claude_call, "commands", "true"), both());
  REQUIRE(ok);
  CHECK(ok->commands_);
  CHECK(contract::validate_input(with(codex_call, "commands", "true"), both()));
  CHECK(reason(with(claude_call, "commands", "1"), both()) == "commands must be a boolean");

  auto const no_commands = *contract::validate_limits(with(v2_limits, "commands", ""));
  CHECK(reason(with(claude_call, "commands", "true"), no_commands) == "commands are not granted for the vendor");
  CHECK(reason(with(codex_call, "commands", "true"), no_commands) == "commands are not granted for the vendor");
  CHECK(contract::validate_input(with(claude_call, "commands", "false"), no_commands));
  // Only Claude's commands granted: Codex still has none.
  auto const claude_commands =
      *contract::validate_limits(with(v2_limits, "commands", R"({"claude":{"prefixes":[["make","test"]]}})"));
  CHECK(reason(with(codex_call, "commands", "true"), claude_commands) == "commands are not granted for the vendor");

  // A Codex Edit or Write runs workspace-write, which needs commands.codex (ADR-0107 section 3); Claude's Edit does not.
  CHECK(reason(with(codex_call, "tools", R"(["Read","Edit"])"), no_commands) ==
        "Edit or Write on codex needs the grant's commands.codex");
  CHECK(reason(with(codex_call, "tools", R"(["Write"])"), claude_commands) ==
        "Edit or Write on codex needs the grant's commands.codex");
  CHECK(contract::validate_input(with(codex_call, "tools", R"(["Read","Edit"])"), both()));
  CHECK(contract::validate_input(with(claude_call, "tools", R"(["Edit"])"), no_commands));
  // A read-only Codex call needs no commands grant.
  CHECK(contract::validate_input(with(codex_call, "tools", R"(["Read","Grep","Glob"])"), no_commands));
}

TEST_CASE("A version 1 input keeps version 1's rules under any grant", "[host][agent_contract][v2]") {
  constexpr auto v1_call =
      R"({"vendor":"claude","prompt":"hello","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":600000})";
  auto const call = contract::validate_input(v1_call, *contract::validate_limits(v1_limits));
  REQUIRE(call);
  CHECK(call->contract_ == 1);
  CHECK_FALSE(call->commands_);
  // Version 1 has no commands or codex, even under a grant that names them.
  CHECK(reason(with(v1_call, "commands", "true"), both()) == "input has an unknown field");
  CHECK(reason(with(with(v1_call, "vendor", R"("codex")"), "model", R"("gpt-6.2-astra")"), both()) ==
        "vendor must be claude and granted");
  // Under a version 2 grant, a version 1 call sees only Claude's models.
  CHECK(contract::validate_input(with(v1_call, "model", R"("sonnet")"), both()));
  CHECK(reason(with(v1_call, "model", R"("gpt-6.2-astra")"), both()) == "model is not granted");
}

TEST_CASE("A Codex schema must be within the strict subset (D14 a)", "[host][agent_contract][v2]") {
  constexpr auto strict =
      R"({"type":"object","properties":{"findings":{"type":"array","items":{"type":"object","properties":{"file":{"type":"string","description":"path"},"severity":{"enum":["low","high"]},"note":{"anyOf":[{"type":"string"},{"type":"null"}]}},"required":["file","severity","note"],"additionalProperties":false}},"verdict":{"$ref":"#/$defs/verdict"}},"required":["findings","verdict"],"additionalProperties":false,"$defs":{"verdict":{"type":"string","enum":["pass","fail"]}}})";
  CHECK_FALSE(contract::strict_schema_violation(strict));
  CHECK(contract::validate_input(with(codex_call, "schema", strict), both()));

  struct case_t {
    std::string_view schema_;
    std::string_view pointer_;
  };
  auto const cases = std::array{
      // A property missing from `required`.
      case_t{
          R"({"type":"object","properties":{"a":{"type":"string"},"b":{"type":"string"}},"required":["a"],"additionalProperties":false})",
          "/required"},
      // `additionalProperties` missing, and true.
      case_t{R"({"type":"object","properties":{"a":{"type":"string"}},"required":["a"]})", "/additionalProperties"},
      case_t{R"({"type":"object","properties":{},"additionalProperties":true})", "/additionalProperties"},
      // A keyword outside the list, at the root and nested.
      case_t{R"({"type":"object","properties":{},"additionalProperties":false,"minProperties":1})", "/minProperties"},
      case_t{
          R"({"type":"object","properties":{"a":{"type":"string","pattern":"^x"}},"required":["a"],"additionalProperties":false})",
          "/properties/a/pattern"},
      // Nested objects follow the same rules; a key with `/` or `~` is escaped.
      case_t{
          R"({"type":"object","properties":{"a/b":{"type":"object","properties":{"c":{"type":"string"}},"required":[],"additionalProperties":false}},"required":["a/b"],"additionalProperties":false})",
          "/properties/a~1b/required"},
      case_t{
          R"({"type":"object","properties":{"x":{"type":"array","items":{"type":"object","properties":{"y~":{"type":"integer","minimum":0}},"required":["y~"],"additionalProperties":false}}},"required":["x"],"additionalProperties":false})",
          "/properties/x/items/properties/y~0/minimum"},
      case_t{
          R"({"type":"object","properties":{"v":{"anyOf":[{"type":"string"},{"oneOf":[]}]}},"required":["v"],"additionalProperties":false})",
          "/properties/v/anyOf/1/oneOf"},
      case_t{R"({"type":"object","properties":{},"additionalProperties":false,"$defs":{"d":{"type":"object","properties":{}}}})",
             "/$defs/d/additionalProperties"},
      // OpenAI's strict mode wants a `type` beside every `const` (seen live, proposal 0023 check C7).
      case_t{
          R"({"type":"object","properties":{"mode":{"const":"fast"}},"required":["mode"],"additionalProperties":false})",
          "/properties/mode/type"},
      case_t{
          R"({"type":"object","properties":{"v":{"anyOf":[{"type":"string","const":"a"},{"const":"b"}]}},"required":["v"],"additionalProperties":false})",
          "/properties/v/anyOf/1/type"},
      // The root is an object schema.
      case_t{R"({"type":"string"})", "/type"},
      case_t{R"({"properties":{},"additionalProperties":false})", "/type"},
  };
  for (auto const& each : cases) {
    CAPTURE(each.schema_);
    CHECK(contract::strict_schema_violation(each.schema_) == std::optional<std::string>{each.pointer_});
    CHECK(reason(with(codex_call, "schema", each.schema_), both()) == std::format("schema_not_strict:{}", each.pointer_));
    // The same schema on a Claude call is accepted: Claude's --json-schema takes more of JSON Schema.
    CHECK(contract::validate_input(with(claude_call, "schema", each.schema_), both()));
  }
}

TEST_CASE("A version 2 result names its vendor's implementation and carries commands", "[host][agent_contract][v2]") {
  auto value      = contract::result{};
  value.contract_ = 2;
  value.outcome_  = contract::outcome::completed;
  value.answer_   = "ok";
  CHECK(
      *contract::to_json(value) ==
      R"({"outcome":"completed","vendor":"claude","implementation":"agent.run/claude-headless@2","answer":"ok","permission_denials":[],"commands":[],"commands_truncated":false})");

  value.vendor_   = "codex";
  value.commands_ = {contract::command_record{"make test", 0, "ran"}, contract::command_record{"curl x", std::nullopt, "denied"}};
  value.stream_   = contract::stream_info{"/e/run/act.jsonl", std::string(64, 'd')};
  CHECK(
      *contract::to_json(value) ==
      R"({"outcome":"completed","vendor":"codex","implementation":"agent.run/codex-exec@1","answer":"ok","permission_denials":[],"commands":[{"command":"make test","exit_code":0,"status":"ran"},{"command":"curl x","exit_code":null,"status":"denied"}],"commands_truncated":false,"stream":"/e/run/act.jsonl","stream_sha256":"dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"})");

  // At most 64 commands.
  auto short_commands      = contract::result{};
  short_commands.contract_ = 2;
  short_commands.outcome_  = contract::outcome::completed;
  for (auto i = 0; i < 70; ++i) {
    short_commands.commands_.push_back({"make test", i, "ran"});
  }
  auto const short_text = contract::to_json(short_commands);
  REQUIRE(short_text);
  CHECK(json::document::parse(*short_text)->root().at_key("commands")->get_array()->size() == 64);
  CHECK(short_text->contains(R"("commands_truncated":true)"));

  // Each cut at 512 bytes on a character boundary, and the list within 24,576 encoded bytes (ADR-0107 section 6).
  auto many      = contract::result{};
  many.contract_ = 2;
  many.outcome_  = contract::outcome::completed;
  for (auto i = 0; i < 70; ++i) {
    many.commands_.push_back({std::string(511, 'a') + "\xC3\xA9", i, "ran"});
  }
  auto const text = contract::to_json(many);
  REQUIRE(text);
  auto const document = json::document::parse(*text);
  REQUIRE(document);
  auto const commands = document->root().at_key("commands")->get_array();
  REQUIRE(commands);
  CHECK(commands->size() < 64);
  CHECK(json::minify(*document->root().at_key("commands"))->size() <= contract::max_commands_bytes);
  CHECK(document->root().at_key("commands_truncated")->get<bool>() == true);
  CHECK((*commands->begin()).at_key("command")->get<std::string_view>()->size() == 511);

  auto launch      = contract::result{};
  launch.contract_ = 2;
  launch.vendor_   = "codex";
  launch.outcome_  = contract::outcome::launch_failure;
  launch.reason_   = contract::launch_reason::codex_version;
  CHECK(
      *contract::to_json(launch) ==
      R"({"outcome":"launch_failure","vendor":"codex","implementation":"agent.run/codex-exec@1","permission_denials":[],"reason":"codex_version","commands":[],"commands_truncated":false})");
  CHECK(contract::name(contract::launch_reason::codex_not_found) == "codex_not_found");

  // Version 1's encoding ignores the version 2 fields.
  auto v1     = contract::result{};
  v1.outcome_ = contract::outcome::completed;
  v1.answer_  = "ok";
  v1.vendor_  = "codex";
  v1.commands_.push_back({"make", 0, "ran"});
  CHECK(
      *contract::to_json(v1) ==
      R"({"outcome":"completed","vendor":"claude","implementation":"agent.run/claude-headless@1","answer":"ok","permission_denials":[]})");
}
