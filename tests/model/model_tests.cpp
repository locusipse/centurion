/**
 * @file
 * @brief Verifies provider-neutral model requests, failures, and response normalization.
 *
 * The suite exercises HTTP failure classification, retry guidance, bounded metadata, streaming adapters, usage, and
 * cancellation shared by daemon-owned provider integrations.
 */
#include <catch2/catch_test_macros.hpp>

import centurion.http;
import centurion.model;
import std;

TEST_CASE("model failures preserve rate-limit delay for policy", "[model][classification][rate-limit]") {
  const auto headers = std::array{
      centurion::http::header{.name_ = "Retry-After", .value_ = " 7 "},
  };
  const auto failure = centurion::model::classify_provider_error(
      429L, headers, R"json({"error":{"type":"rate_limit_error","code":"rate_limit_exceeded","message":"slow down"}})json");

  CHECK(failure.class_ == centurion::model::failure_class::rate_limited);
  CHECK(failure.recovery_ == centurion::model::recovery_hint::policy_rate_limit);
  REQUIRE(failure.retry_after_.has_value());
  CHECK(*failure.retry_after_ == std::chrono::seconds(7));
  CHECK(failure.provider_type_ == "rate_limit_error");
  CHECK(failure.provider_code_ == "rate_limit_exceeded");
  CHECK(failure.message_ == "slow down");
}

TEST_CASE("model failures distinguish exhausted quota from temporary throttling", "[model][classification][quota]") {
  const auto failure = centurion::model::classify_provider_error(
      403L, {}, R"json({"error":{"type":"permission_error","code":"insufficient_quota","message":"quota exhausted"}})json");

  CHECK(failure.class_ == centurion::model::failure_class::quota_exhausted);
  CHECK(failure.recovery_ == centurion::model::recovery_hint::failover);
}

TEST_CASE("model failures classify in-stream context and safety errors", "[model][classification][stream]") {
  SECTION("context") {
    const auto failure = centurion::model::classify_provider_error(
        200L, {}, R"json({"type":"error","code":"context_length_exceeded","message":"input exceeds context"})json");
    CHECK(failure.class_ == centurion::model::failure_class::context_exceeded);
    CHECK(failure.recovery_ == centurion::model::recovery_hint::compact_then_retry);
  }

  SECTION("safety") {
    const auto failure = centurion::model::classify_provider_error(
        400L, {},
        R"json({"error":{"type":"invalid_request_error","code":"content_policy_violation","message":"request rejected"}})json");
    CHECK(failure.class_ == centurion::model::failure_class::safety_refusal);
    CHECK(failure.recovery_ == centurion::model::recovery_hint::stop);
  }
}

TEST_CASE("authoritative HTTP status survives malformed provider JSON", "[model][classification][malformed]") {
  const auto unavailable = centurion::model::classify_provider_error(503L, {}, "not-json");
  CHECK(unavailable.class_ == centurion::model::failure_class::unavailable);
  CHECK(unavailable.recovery_ == centurion::model::recovery_hint::retry_then_failover);
  CHECK(unavailable.message_ == "Provider returned malformed error JSON");

  const auto invalid = centurion::model::classify_provider_error(200L, {}, "not-json");
  CHECK(invalid.class_ == centurion::model::failure_class::invalid_response);
  CHECK(invalid.recovery_ == centurion::model::recovery_hint::repair_then_failover);
}

TEST_CASE("model transport mapping separates cancellation deadline and malformed response",
          "[model][classification][transport]") {
  const auto cancelled = centurion::model::classify_transport(
      centurion::http::error{.code_ = centurion::http::error_code::cancelled, .message_ = "cancelled"});
  CHECK(cancelled.class_ == centurion::model::failure_class::cancelled);
  CHECK(cancelled.recovery_ == centurion::model::recovery_hint::stop);

  const auto deadline = centurion::model::classify_transport(
      centurion::http::error{.code_ = centurion::http::error_code::deadline_exceeded, .message_ = "deadline"});
  CHECK(deadline.class_ == centurion::model::failure_class::deadline_exceeded);
  CHECK(deadline.recovery_ == centurion::model::recovery_hint::retry_then_failover);

  const auto oversized = centurion::model::classify_transport(
      centurion::http::error{.code_ = centurion::http::error_code::response_too_large, .message_ = "too large"});
  CHECK(oversized.class_ == centurion::model::failure_class::invalid_response);
  CHECK(oversized.recovery_ == centurion::model::recovery_hint::repair_then_failover);
}

TEST_CASE("model failure diagnostics and retry metadata remain bounded", "[model][classification][bounds]") {
  const auto headers = std::array{
      centurion::http::header{.name_ = "retry-after", .value_ = "not-delta-seconds"},
  };
  const auto message = std::string(5000U, 'x');
  const auto json    = std::format(R"json({{"error":{{"message":"{}"}}}})json", message);
  const auto failure = centurion::model::classify_provider_error(500L, headers, json);

  CHECK(failure.class_ == centurion::model::failure_class::unavailable);
  CHECK_FALSE(failure.retry_after_.has_value());
  CHECK(failure.message_.size() == 4096U);
}
