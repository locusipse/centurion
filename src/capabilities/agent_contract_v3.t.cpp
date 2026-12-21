// Exercises version 3 of the agent activity's contract: the input's `isolation`, the grant's `isolated_worktrees` and the
// result's isolated workspace. Versions 1 and 2 are pinned by their own tests and change in nothing here.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.agent_contract;

namespace {

namespace contract = centurion::capabilities::agent_contract;
namespace json     = centurion::engine::json;

constexpr auto v2_limits =
    R"({"repository":"/work/repo","vendors":["claude","codex"],"models":{"claude":["haiku"],"codex":["gpt-6.2-astra"]},"efforts":{"claude":["low"],"codex":["high"]},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":5,"max_deadline_ms":1200000})";
constexpr auto v3_limits =
    R"({"repository":"/work/repo","vendors":["claude","codex"],"models":{"claude":["haiku"],"codex":["gpt-6.2-astra"]},"efforts":{"claude":["low"],"codex":["high"]},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":5,"max_deadline_ms":1200000,"isolated_worktrees":3})";

auto call(int contract, bool isolated) -> std::string {
  return std::format(
      R"({{"contract":{},"vendor":"claude","prompt":"edit it","model":"haiku","effort":"low","max_budget_usd":1,"deadline_ms":600000{}}})",
      contract, isolated ? R"(,"isolation":"worktree")" : "");
}

auto reason(std::string_view input, std::string_view limits) -> std::string {
  auto const granted = contract::validate_limits(limits);
  REQUIRE(granted);
  auto const checked = contract::validate_input(input, *granted);
  return checked ? std::string{} : checked.error();
}

auto parsed(contract::result value) -> json::document {
  auto const text = contract::to_json(std::move(value));
  REQUIRE(text);
  auto document = json::document::parse(*text);
  REQUIRE(document);
  return std::move(*document);
}

} // namespace

TEST_CASE("Version 3's schemas are canonical, distinct from version 2's and in the capability's", "[host][agent_contract][v3]") {
  for (auto const schema :
       {contract::input_schema_v3_json(), contract::result_schema_v3_json(), contract::limits_schema_v3_json()}) {
    auto const document = json::document::parse(schema);
    REQUIRE(document);
    CHECK(*json::minify(document->root()) == schema);
  }
  CHECK(contract::input_schema_v3_sha256() == centurion::engine::crypto::sha256_hex(contract::input_schema_v3_json()));
  CHECK(contract::input_schema_v3_sha256() != contract::input_schema_v2_sha256());
  CHECK(contract::result_schema_v3_sha256() != contract::result_schema_v2_sha256());
  CHECK(contract::limits_schema_v3_sha256() != contract::limits_schema_v2_sha256());
  CHECK(contract::input_schema_v3_json().find("contract") == std::string_view::npos);
  CHECK(contract::capability_input_schema_json().find(R"("contract":{"const":3})") != std::string::npos);
  CHECK(contract::capability_result_schema_json().find(contract::result_schema_v3_json()) != std::string::npos);
  CHECK(contract::capability_limits_schema_json().find(contract::limits_schema_v3_json()) != std::string::npos);
}

TEST_CASE("A grant with isolated_worktrees is version 3's, bounded from 0 to 64", "[host][agent_contract][v3]") {
  auto const granted = contract::validate_limits(v3_limits);
  REQUIRE(granted);
  CHECK(granted->shape_ == 3);
  CHECK(granted->isolated_worktrees_ == 3);
  auto const plain = contract::validate_limits(v2_limits);
  REQUIRE(plain);
  CHECK(plain->shape_ == 2);
  CHECK(plain->isolated_worktrees_ == 0);
  auto const text = std::string{v3_limits};
  for (auto const bad : {"65", "-1", "1.5", "\"4\""}) {
    auto changed = text;
    changed.replace(changed.find(":3}"), 3, std::format(":{}}}", bad));
    CHECK_FALSE(contract::validate_limits(changed));
  }
}

TEST_CASE("Isolation is version 3's alone and needs a grant that allows a worktree", "[host][agent_contract][v3]") {
  CHECK(reason(call(3, true), v3_limits).empty());
  CHECK(reason(call(3, false), v3_limits).empty());
  CHECK(reason(call(3, false), v2_limits).empty());
  // Under a version 2 grant, or one that allows none, an isolated call is refused before launch.
  CHECK(reason(call(3, true), v2_limits) == "isolation needs a version 3 grant whose isolated_worktrees is above 0");
  auto none = std::string{v3_limits};
  none.replace(none.find(":3}"), 3, ":0}");
  CHECK(reason(call(3, true), none) == "isolation needs a version 3 grant whose isolated_worktrees is above 0");
  // Version 2's input stays closed: it has no isolation.
  CHECK(reason(call(2, true), v3_limits) == "input has an unknown field");
  auto other = call(3, true);
  other.replace(other.find("\"worktree\""), 10, "\"branch\"");
  CHECK(reason(other, v3_limits) == "isolation must be \"worktree\"");
  CHECK(reason(R"({"contract":4,"vendor":"claude","prompt":"x","model":"haiku","effort":"low","deadline_ms":600000})",
               v3_limits) == "contract must be 2 or 3");
  auto const granted = contract::validate_limits(v3_limits);
  auto const checked = contract::validate_input(call(3, true), *granted);
  REQUIRE(checked);
  CHECK(checked->contract_ == 3);
  CHECK(checked->isolation_);
}

TEST_CASE("Version 3's result adds the isolated workspace; versions 1 and 2 never carry it", "[host][agent_contract][v3]") {
  auto value       = contract::result{};
  value.outcome_   = contract::outcome::completed;
  value.vendor_    = "claude";
  value.answer_    = "done";
  value.workspace_ = contract::workspace_info{.path_        = "/w/root.calls/a",
                                              .base_commit_ = std::string(40, 'a'),
                                              .isolated_    = true,
                                              .kept_        = true,
                                              .head_commit_ = std::string(40, 'b'),
                                              .ref_         = "refs/centurion/calls/a",
                                              .store_       = "/state/states/r.git"};
  value.contract_  = 3;
  auto const kept  = parsed(value);
  auto const space = kept.root().at_key("workspace");
  REQUIRE(space);
  CHECK(space->at_key("isolated")->get<bool>() == true);
  CHECK(space->at_key("kept")->get<bool>() == true);
  CHECK(space->at_key("head_commit")->get<std::string_view>() == std::string(40, 'b'));
  CHECK(space->at_key("ref")->get<std::string_view>() == "refs/centurion/calls/a");
  CHECK(space->at_key("store")->get<std::string_view>() == "/state/states/r.git");

  value.workspace_->kept_ = false;
  auto const removed      = parsed(value);
  CHECK(removed.root().at_key("workspace")->at_key("kept")->get<bool>() == false);
  CHECK_FALSE(removed.root().at_key("workspace")->at_key("head_commit"));
  CHECK_FALSE(removed.root().at_key("workspace")->at_key("store"));

  for (auto const version : {1U, 2U}) {
    value.contract_   = version;
    auto const before = parsed(value);
    CHECK_FALSE(before.root().at_key("workspace")->at_key("isolated"));
    CHECK_FALSE(before.root().at_key("workspace")->at_key("kept"));
  }
}
