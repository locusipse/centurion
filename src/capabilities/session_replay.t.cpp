#include <catch2/catch_test_macros.hpp>

import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.capabilities.session_replay;
import std;

namespace {

namespace cap    = centurion::engine::capability;
namespace json   = centurion::engine::json;
namespace replay = centurion::capabilities::session_replay;

constexpr auto task_digest       = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
constexpr auto other_task_digest = "559aead08264d5795d3909718cdd05abd49572e84fe55590eef31a88a08fdffd";
constexpr auto fixture           = "colours-v1";
constexpr auto profile           = "codex-exec";

auto input(std::string_view task = "T-001", std::string_view digest = task_digest, int deadline = 60'000,
           std::string_view selected = profile) -> std::string {
  return std::format(
      R"({{"vendor":"codex","task_sha256":"{}","deadline_ms":{},"mode":"headless","fixture":"colours-v1","profile":"{}","task":"{}"}})",
      digest, deadline, selected, task);
}

auto approval() -> replay::record {
  auto const digest = replay::input_digest(input());
  REQUIRE(digest.has_value());
  return {.input_sha256_ = *digest, .task_sha256_ = task_digest, .fixture_ = fixture, .profile_ = profile};
}

auto invoke(cap::capability& implementation, std::string_view source, std::string_view grant, std::stop_token stop = {})
    -> cap::call_outcome {
  auto data   = json::document::parse(source);
  auto limits = json::document::parse(grant);
  REQUIRE(data.has_value());
  REQUIRE(limits.has_value());
  auto executor = centurion::engine::async::manual_executor{};
  auto scope    = centurion::engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> centurion::engine::async::task<void> {
    auto context          = cap::capability_context{};
    context.cancellation_ = stop;
    result                = co_await implementation.call(std::move(context), data->root(), limits->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

constexpr auto limits =
    R"({"vendor":"codex","mode":"headless","fixture":"colours-v1","profile":"codex-exec","deadline_ms":60000})";

} // namespace

TEST_CASE("session replay canonicalizes the exact request schema", "[host][session_replay]") {
  auto const canonical = std::format(
      R"({{"deadline_ms":60000,"fixture":"colours-v1","mode":"headless","profile":"codex-exec","task":"T-001","task_sha256":"{}","vendor":"codex"}})",
      task_digest);
  auto const digest = replay::input_digest(input());
  REQUIRE(digest.has_value());
  auto const reordered    = replay::input_digest(" \n" + canonical + " ");
  auto const other_task   = replay::input_digest(input("T-002"));
  auto const other_digest = replay::input_digest(input("T-001", other_task_digest));
  REQUIRE(reordered.has_value());
  REQUIRE(other_task.has_value());
  REQUIRE(other_digest.has_value());
  CHECK(*reordered == *digest);
  CHECK(*other_task != *digest);
  CHECK(*other_digest != *digest);
  CHECK_FALSE(replay::input_digest(input("T-001", "invalid")).has_value());
  CHECK_FALSE(replay::input_digest(input("with/slash")).has_value());
  CHECK_FALSE(replay::input_digest(input("T-001", task_digest, 0)).has_value());
  CHECK_FALSE(replay::input_digest(input() + "trailing junk").has_value());
  CHECK_FALSE(replay::input_digest(std::string(4096, ' ') + input()).has_value());
}

TEST_CASE("session replay emits the same sanitized receipt as its value and record", "[host][session_replay]") {
  auto implementation = replay::make({approval()});
  REQUIRE(implementation.has_value());
  auto const& descriptor = (*implementation)->descriptor();
  CHECK(descriptor.name_ == "session.run");
  CHECK(descriptor.version_ == 1);
  CHECK(descriptor.implementation_ == "replay");
  CHECK(descriptor.default_ == cap::call_default::once);
  auto result = invoke(**implementation, input(), limits);
  REQUIRE(result.has_value());
  auto value    = json::minify(result->value_.root());
  auto recorded = json::minify(result->recorded_.root());
  REQUIRE(value.has_value());
  REQUIRE(recorded.has_value());
  CHECK(*recorded == *value);
  CHECK(
      *value ==
      R"({"outcome":"completed","vendor":"codex","mode":"headless","fixture":"colours-v1","task":"T-001","profile":"codex-exec","implementation":"replay"})");
}

TEST_CASE("session replay rejects misses and out-of-grant identities", "[host][session_replay]") {
  auto const implementation = replay::make({approval()});
  REQUIRE(implementation.has_value());

  auto miss = invoke(**implementation, input("T-002"), limits);
  REQUIRE_FALSE(miss.has_value());
  CHECK(miss.error().code_ == "replay_miss");
  CHECK_FALSE(miss.error().retryable_);

  auto changed_digest = invoke(**implementation, input("T-001", other_task_digest), limits);
  REQUIRE_FALSE(changed_digest.has_value());
  CHECK(changed_digest.error().code_ == "replay_miss");

  auto changed_profile = invoke(**implementation, input("T-001", task_digest, 60000, "codex-interactive"), limits);
  REQUIRE_FALSE(changed_profile.has_value());
  CHECK(changed_profile.error().code_ == "replay_not_authorized");

  auto longer = invoke(**implementation, input("T-001", task_digest, 60001), limits);
  REQUIRE_FALSE(longer.has_value());
  CHECK(longer.error().code_ == "replay_not_authorized");

  auto absent = invoke(**implementation, input(), "{}");
  REQUIRE_FALSE(absent.has_value());
  CHECK(absent.error().code_ == "replay_not_authorized");

  auto stopper = std::stop_source{};
  REQUIRE(stopper.request_stop());
  auto stopped = invoke(**implementation, input(), limits, stopper.get_token());
  REQUIRE_FALSE(stopped.has_value());
  CHECK(stopped.error().code_ == "replay_stopped");
}

TEST_CASE("session replay checks record fields independently and refuses ambiguous approval", "[host][session_replay]") {
  auto entry = approval();
  CHECK_FALSE(replay::make({}).has_value());
  CHECK_FALSE(replay::make({entry, entry}).has_value());
  CHECK_FALSE(replay::make(std::vector(257, entry)).has_value());
  entry.contract_version_ = 2;
  CHECK_FALSE(replay::make({entry}).has_value());

  entry               = approval();
  entry.fixture_      = "other-fixture";
  auto implementation = replay::make({entry});
  REQUIRE(implementation.has_value());
  auto missed = invoke(**implementation, input(), limits);
  REQUIRE_FALSE(missed.has_value());
  CHECK(missed.error().code_ == "replay_miss");

  entry              = approval();
  entry.task_sha256_ = other_task_digest;
  implementation     = replay::make({entry});
  REQUIRE(implementation.has_value());
  missed = invoke(**implementation, input(), limits);
  REQUIRE_FALSE(missed.has_value());
  CHECK(missed.error().code_ == "replay_miss");
}
