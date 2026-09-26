/**
 * @file
 * @brief Exercises public runtime configuration and shared budget invariants.
 *
 * These tests use the consumer-facing policy module, proving configuration is
 * inspectable without secrets and all descendants share one frozen run budget.
 * @see centurion.runtime.policy
 */
#include <catch2/catch_test_macros.hpp>

import centurion.runtime.policy;
import std;

namespace {

using centurion::runtime_policy::configuration_entry;
using centurion::runtime_policy::configuration_source;
using centurion::runtime_policy::resource_request;

} // namespace

TEST_CASE("effective configuration gives invocation precedence and redacts secrets", "[runtime][configuration][happy]") {
  const std::array profile{configuration_entry{"startup_timeout", "10s"}, configuration_entry{"idle_grace", "0s"},
                           configuration_entry{"api_key", "profile-secret"}, configuration_entry{"input_bytes", "2048"}};
  const std::array invocation{configuration_entry{"startup_timeout", "20s"}, configuration_entry{"credential", "call-secret"}};

  const auto configured = centurion::runtime_policy::resolve_configuration(profile, invocation);
  REQUIRE(configured.has_value());
  CHECK(configured->startup_timeout_ == std::chrono::seconds(20));
  CHECK(configured->idle_grace_ == std::chrono::milliseconds::zero());
  CHECK(configured->graceful_shutdown_ == std::chrono::seconds(30));
  CHECK(configured->ceiling_.input_bytes_ == 2048U);
  CHECK(configured->fingerprint_.size() == 64U);
  CHECK(configured->fingerprint_.find("secret") == std::string::npos);
  CHECK(centurion::runtime_policy::policy_snapshot_json(*configured).find("profile-secret") == std::string::npos);
  CHECK(centurion::runtime_policy::policy_snapshot_json(*configured).find("\"startup_timeout\":\"invocation\"") !=
        std::string::npos);
  CHECK(centurion::runtime_policy::budget_snapshot_json(*configured).find("\"input_bytes\":2048") != std::string::npos);
  CHECK(std::ranges::none_of(configured->provenance_,
                             [](const auto& item) { return item.key_ == "api_key" || item.key_ == "credential"; }));
  const auto startup =
      std::ranges::find_if(configured->provenance_, [](const auto& item) { return item.key_ == "startup_timeout"; });
  REQUIRE(startup != configured->provenance_.end());
  CHECK(startup->source_ == configuration_source::invocation);
}

TEST_CASE("omitted settings retain documented defaults and no-work consumes no budget", "[runtime][configuration][empty-null]") {
  const auto configured = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configured.has_value());
  CHECK(configured->startup_timeout_ == std::chrono::seconds(30));
  CHECK(configured->idle_grace_ == std::chrono::seconds(60));
  CHECK(configured->force_stop_grace_ == std::chrono::seconds(5));

  centurion::runtime_policy::shared_budget budget(configured->ceiling_);
  const auto                               snapshot = budget.snapshot();
  CHECK(snapshot.available_activities_ == 4U);
  CHECK(snapshot.remaining_input_bytes_ == 1U * 1024U * 1024U);
  CHECK(snapshot.pending_reservations_ == 0U);
}

TEST_CASE("invalid configuration and token requests without a ceiling refuse admission", "[runtime][configuration][error]") {
  const std::array unknown{configuration_entry{"surprise", "1"}};
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(unknown, {}).has_value());
  const std::array invalid_duration{configuration_entry{"startup_timeout", "-1s"}};
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(invalid_duration, {}).has_value());
  const std::array oversized{configuration_entry{"result_bytes", "1073741825"}};
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(oversized, {}).has_value());

  centurion::runtime_policy::resource_ceiling ceiling;
  centurion::runtime_policy::shared_budget    budget(ceiling);
  CHECK_FALSE(budget.reserve("attempt-a", resource_request{.tokens_ = 1U}).has_value());
  CHECK_FALSE(budget.reserve("attempt-wide", resource_request{.input_bytes_ = ceiling.input_bytes_ + 1U}).has_value());
}

TEST_CASE("a token_limit is admitted as the run's token ceiling, and frozen into the budget snapshot",
          "[runtime][configuration][tokens][6601]") {
  // ADR-0070: trust is checked per attempt, where the vendor is known, so the
  // policy no longer refuses a ceiling for want of a host-wide adapter.
  const std::array limited{configuration_entry{"token_limit", "50000"}};
  const auto       resolved = centurion::runtime_policy::resolve_configuration(limited, {});
  INFO((resolved.has_value() ? std::string{} : resolved.error()));
  REQUIRE(resolved.has_value());
  CHECK(resolved->ceiling_.token_limit_ == std::optional<std::uint64_t>{50000U});
  CHECK(centurion::runtime_policy::budget_snapshot_json(*resolved).ends_with(
      R"json(,"run_deadline_ms":1800000,"tokens":50000})json"));

  // No limit: exactly the six keys every existing run was admitted with, and
  // the fingerprint it always had.
  const auto unlimited = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(unlimited.has_value());
  CHECK(
      centurion::runtime_policy::budget_snapshot_json(*unlimited) ==
      R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json");
  CHECK(resolved->fingerprint_ != unlimited->fingerprint_);

  // Zero, and anything a SQLite integer cannot hold, are refused.
  const std::array zero{configuration_entry{"token_limit", "0"}};
  const std::array too_large{configuration_entry{"token_limit", "9223372036854775808"}};
  const std::array largest{configuration_entry{"token_limit", "9223372036854775807"}};
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(zero, {}).has_value());
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(too_large, {}).has_value());
  CHECK(centurion::runtime_policy::resolve_configuration(largest, {}).has_value());
}

TEST_CASE("duration configuration accepts equivalent units and rejects invalid boundaries",
          "[runtime][configuration][duration]") {
  const std::array milliseconds{configuration_entry{"startup_timeout", "30000ms"},
                                configuration_entry{"run_deadline", "86400000ms"}};
  const std::array seconds{configuration_entry{"startup_timeout", "30s"}, configuration_entry{"run_deadline", "86400s"}};
  const auto       from_milliseconds = centurion::runtime_policy::resolve_configuration(milliseconds, {});
  const auto       from_seconds      = centurion::runtime_policy::resolve_configuration(seconds, {});
  REQUIRE(from_milliseconds.has_value());
  REQUIRE(from_seconds.has_value());
  CHECK(from_milliseconds->startup_timeout_ == from_seconds->startup_timeout_);
  CHECK(from_milliseconds->ceiling_.run_deadline_ == from_seconds->ceiling_.run_deadline_);

  const std::array zero{configuration_entry{"startup_timeout", "0ms"}};
  const std::array negative{configuration_entry{"startup_timeout", "-1ms"}};
  const std::array over_limit{configuration_entry{"run_deadline", "86400001ms"}};
  const std::array overflow{configuration_entry{"run_deadline", "18446744073709551616ms"}};
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(zero, {}).has_value());
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(negative, {}).has_value());
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(over_limit, {}).has_value());
  CHECK_FALSE(centurion::runtime_policy::resolve_configuration(overflow, {}).has_value());
}

TEST_CASE("concurrent reservations serialize against one shared run ceiling", "[runtime][budget][concurrency]") {
  centurion::runtime_policy::resource_ceiling ceiling{
      .input_bytes_ = 100U, .result_bytes_ = 100U, .evidence_bytes_ = 100U, .activity_concurrency_ = 2U, .attempt_ceiling_ = 2U};
  centurion::runtime_policy::shared_budget budget(ceiling);
  std::barrier                             start(3);
  const auto                               reserve = [&](std::string id) {
    start.arrive_and_wait();
    return budget.reserve(std::move(id), resource_request{.input_bytes_ = 60U});
  };
  auto first  = std::async(std::launch::async, reserve, "attempt-a");
  auto second = std::async(std::launch::async, reserve, "attempt-b");
  start.arrive_and_wait();
  CHECK(first.get().has_value() != second.get().has_value());
  CHECK(budget.snapshot().pending_reservations_ == 1U);
}

TEST_CASE("concurrent descendants reserve one run ceiling and settlement is idempotent", "[runtime][budget][happy]") {
  centurion::runtime_policy::resource_ceiling ceiling{
      .input_bytes_ = 100U, .result_bytes_ = 100U, .evidence_bytes_ = 100U, .activity_concurrency_ = 2U, .attempt_ceiling_ = 3U};
  centurion::runtime_policy::shared_budget budget(ceiling);
  const auto first  = budget.reserve("attempt-a", resource_request{.input_bytes_ = 40U, .result_bytes_ = 20U});
  const auto second = budget.reserve("attempt-b", resource_request{.input_bytes_ = 50U, .result_bytes_ = 20U});
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK_FALSE(budget.reserve("attempt-c", resource_request{.input_bytes_ = 1U}).has_value());

  REQUIRE(budget.settle(*first, resource_request{.input_bytes_ = 10U, .result_bytes_ = 5U}).has_value());
  REQUIRE(budget.settle(*first, resource_request{.input_bytes_ = 10U, .result_bytes_ = 5U}).has_value());
  const auto snapshot = budget.snapshot();
  CHECK(snapshot.remaining_input_bytes_ == 40U);
  CHECK(snapshot.pending_reservations_ == 1U);
  CHECK(budget.reserve("attempt-c", resource_request{.input_bytes_ = 40U}).has_value());
  CHECK_FALSE(budget.reserve("attempt-d", resource_request{.input_bytes_ = 1U}).has_value());
}

TEST_CASE("uncertain crashes retain reservations until reconciliation settles evidence", "[runtime][budget][edge]") {
  centurion::runtime_policy::resource_ceiling ceiling{
      .input_bytes_ = 100U, .result_bytes_ = 100U, .evidence_bytes_ = 100U, .activity_concurrency_ = 2U, .attempt_ceiling_ = 2U};
  centurion::runtime_policy::shared_budget budget(ceiling);
  const auto                               crashed = budget.reserve("attempt-crashed", resource_request{.input_bytes_ = 80U});
  REQUIRE(crashed.has_value());
  REQUIRE(budget.mark_uncertain(*crashed).has_value());
  CHECK_FALSE(budget.reserve("retry", resource_request{.input_bytes_ = 30U}).has_value());
  REQUIRE(budget.settle(*crashed, resource_request{.input_bytes_ = 70U}).has_value());
  CHECK(budget.reserve("retry", resource_request{.input_bytes_ = 30U}).has_value());
}
