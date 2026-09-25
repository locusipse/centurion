// The provider activity family's shared contract (plan 1045 task 6591).

#include <catch2/catch_test_macros.hpp>

import centurion.activity;
import centurion.async;
import centurion.extension;
import centurion.provider;
import centurion.store;
import std;

namespace {

using centurion::provider::descriptor;
using centurion::provider::mapping_for;
using centurion::provider::parse_request;
using centurion::provider::tool_access;

/** @brief A handler that is never executed: these cases exercise the contract, not a launch. */
class unused_handler final : public centurion::extension::activity_handler {
public:
  auto execute(centurion::async::task_scope& /*owned_work*/, centurion::activity::activity_context /*context*/)
      -> centurion::async::task<centurion::activity::execution_result> override {
    co_return centurion::activity::execution_result{};
  }
};

auto refusal_of(std::string_view input, std::string_view vendor = "fixture") -> std::string {
  auto parsed = parse_request(vendor, input);
  INFO(input);
  REQUIRE_FALSE(parsed.has_value());
  return parsed.error();
}

} // namespace

TEST_CASE("each vendor's descriptor carries the family's contract", "[provider][6591]") {
  for (const std::string_view vendor : {"claude", "codex", "fixture"}) {
    INFO(vendor);
    auto described = descriptor(vendor);
    REQUIRE(described.has_value());
    CHECK(described->namespace_ == "provider");
    CHECK(described->name_ == std::format("agent.{}", vendor));
    CHECK(described->contract_version_ == 1U);
    CHECK(described->effect_ == centurion::store::activity_effect::at_most_once);
    CHECK(described->required_capabilities_ == std::vector<std::string>{"process.provider.agent"});
    CHECK_FALSE(described->result_nullable_);
    CHECK(described->input_schema_digest_.size() == 64U);
    CHECK(described->result_schema_digest_.size() == 64U);
  }
  CHECK(descriptor("gemini").error().contains("gemini"));
}

TEST_CASE("the input schema digest pins the tool-access mapping", "[provider][6591]") {
  // The scenario: schema digests change when the tool_access mapping changes.
  // Pinned rather than recomputed, so editing what `edit` grants a vendor
  // fails here and forces a deliberate contract-version decision, instead of
  // silently changing what a persisted contract reference means.
  const auto described = descriptor("fixture");
  REQUIRE(described.has_value());
  CHECK(described->input_schema_digest_ == "d9f4b70a507954bd78ed2bb72035dfe4c2b922e93851828b70fe2c71aeac8cb3");
  CHECK(described->result_schema_digest_ == "cef16bd1af95eb1eebb8f84eb50fb8ac4340903b444913ca857a4d81a71917fb");
}

TEST_CASE("edit grants a superset of read-only, and writes only under edit", "[provider][6591]") {
  const auto read = mapping_for(tool_access::read_only);
  const auto edit = mapping_for(tool_access::edit);
  for (const auto& tool : read.claude_allowed_tools_) {
    CHECK(std::ranges::contains(edit.claude_allowed_tools_, tool));
  }
  CHECK_FALSE(std::ranges::contains(read.claude_allowed_tools_, "Edit"));
  CHECK_FALSE(std::ranges::contains(read.claude_allowed_tools_, "Write"));
  CHECK(std::ranges::contains(edit.claude_allowed_tools_, "Edit"));
  CHECK(read.codex_sandbox_ == "read-only");
  CHECK(edit.codex_sandbox_ == "workspace-write");
}

TEST_CASE("the host catalog lists a provider descriptor and holds it to its capability", "[provider][6591]") {
  // What a host registering the fixture vendor advertises: the contract, its
  // effect, and a capability that must be granted — a host cannot authorize
  // provider.agent.fixture while granting it nothing.
  centurion::extension::registry    registry;
  centurion::async::manual_executor executor;
  auto                              described = descriptor("fixture");
  REQUIRE(described.has_value());
  REQUIRE(registry.register_extension(*described, [] { return std::make_unique<unused_handler>(); }, executor).has_value());

  const auto listed = registry.find_descriptor("provider.agent.fixture@1");
  REQUIRE(listed.has_value());
  CHECK(listed->effect_ == centurion::store::activity_effect::at_most_once);
  CHECK(listed->required_capabilities_ == std::vector<std::string>{"process.provider.agent"});

  CHECK_FALSE(registry.authorize("provider.agent.fixture@1", {}).has_value());
  CHECK(registry.authorize("provider.agent.fixture@1", {"process.provider.agent"}).has_value());
}

TEST_CASE("a complete request validates every field", "[provider][6591]") {
  auto parsed = parse_request("claude", R"json({"vendor": "claude", "model": "opus", "brief": "--summarise the repo",
      "workspace": "019e0000-0000-7000-8000-000000000001", "deadline": "900s", "tool_access": "edit",
      "limits": {"token_limit": 50000}})json");
  INFO((parsed.has_value() ? std::string{} : parsed.error()));
  REQUIRE(parsed.has_value());
  CHECK(parsed->vendor_ == "claude");
  CHECK(parsed->model_ == std::optional<std::string>{"opus"});
  // A brief that looks like a flag is data, kept verbatim (tech spec D10).
  CHECK(parsed->brief_ == "--summarise the repo");
  CHECK(parsed->workspace_id_ == "019e0000-0000-7000-8000-000000000001");
  CHECK(parsed->deadline_ == std::optional{std::chrono::milliseconds{900'000}});
  CHECK(parsed->tool_access_ == tool_access::edit);
  CHECK(parsed->token_limit_ == std::optional<std::uint64_t>{50'000U});
}

TEST_CASE("a minimal request leaves every optional field unset", "[provider][6591]") {
  auto parsed = parse_request("fixture", R"json({"vendor": "fixture", "brief": "b", "workspace": "w",
      "tool_access": "read-only"})json");
  REQUIRE(parsed.has_value());
  CHECK_FALSE(parsed->model_.has_value());
  CHECK_FALSE(parsed->deadline_.has_value());
  CHECK_FALSE(parsed->token_limit_.has_value());
  CHECK(parsed->tool_access_ == tool_access::read_only);
}

TEST_CASE("missing vendor, brief or workspace is refused before spawn", "[provider][6591]") {
  // The scenario's three, plus tool_access, which has no safe default: an
  // absent value must not quietly mean either read-only or edit.
  const std::string base = R"json("vendor": "fixture", "brief": "b", "workspace": "w", "tool_access": "edit")json";
  for (const std::string field : {"vendor", "brief", "workspace", "tool_access"}) {
    INFO(field);
    std::string fields = base;
    const auto  start  = fields.find(std::format("\"{}\"", field));
    const auto  end    = fields.find(',', start);
    fields.erase(start, end == std::string::npos ? std::string::npos : end - start + 2);
    if (fields.ends_with(", ")) {
      fields.resize(fields.size() - 2);
    }
    CHECK(refusal_of(std::format("{{{}}}", fields)) == std::format("'{}' is required", field));
  }
}

TEST_CASE("an input cannot redirect to another vendor", "[provider][6591]") {
  CHECK(refusal_of(R"json({"vendor": "claude", "brief": "b", "workspace": "w", "tool_access": "edit"})json", "fixture")
            .contains("provider.agent.fixture"));
}

TEST_CASE("a brief no argv can carry is refused", "[provider][6591]") {
  CHECK(refusal_of(R"json({"vendor": "fixture", "brief": "a\u0000b", "workspace": "w", "tool_access": "edit"})json")
            .contains("NUL"));
  CHECK(refusal_of(R"json({"vendor": "fixture", "brief": "", "workspace": "w", "tool_access": "edit"})json")
            .contains("must not be empty"));
}

TEST_CASE("the request shape is closed and typed", "[provider][6591]") {
  const auto with = [](std::string_view extra) {
    return std::format(R"json({{"vendor": "fixture", "brief": "b", "workspace": "w", "tool_access": "edit"{}}})json", extra);
  };
  CHECK(refusal_of(with(R"json(, "sandbox": "danger")json")).contains("unknown key 'sandbox'"));
  CHECK(refusal_of(R"json({"vendor": "fixture", "brief": "b", "workspace": "w", "tool_access": "admin"})json")
            .contains("\"read-only\" or \"edit\""));
  CHECK(refusal_of(with(R"json(, "deadline": "900")json")).contains("unit suffix"));
  CHECK(refusal_of(with(R"json(, "deadline": "0s")json")).contains("positive duration"));
  CHECK(refusal_of(with(R"json(, "limits": {"token_limit": 0})json")).contains("positive integer"));
  CHECK(refusal_of(with(R"json(, "limits": {"tokens": 5})json")).contains("unknown key 'tokens'"));
  CHECK(refusal_of(with(R"json(, "limits": 5)json")).contains("must be an object"));
  CHECK(refusal_of(with(R"json(, "model": "")json")).contains("'model'"));
  CHECK(refusal_of(R"json({"vendor": 7, "brief": "b", "workspace": "w", "tool_access": "edit"})json")
            .contains("'vendor' must be a string"));
  CHECK(refusal_of("[]").contains("JSON object"));
  CHECK(refusal_of("{").contains("not valid JSON"));
}
