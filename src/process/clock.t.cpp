// The clock capability: its shape and its refusals.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.process.clock;

namespace {

namespace async = centurion::engine::async;
namespace cap   = centurion::engine::capability;
namespace json  = centurion::engine::json;

auto invoke(cap::capability& clock, std::string_view input, std::string_view limits) -> cap::call_outcome {
  auto const data  = json::document::parse(input);
  auto const grant = json::document::parse(limits);
  REQUIRE(data.has_value());
  REQUIRE(grant.has_value());
  auto executor = async::manual_executor{};
  auto scope    = async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> async::task<void> {
    result = co_await clock.call(cap::capability_context{}, data->root(), grant->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

} // namespace

TEST_CASE("clock describes itself", "[process][clock]") {
  auto const  clock = centurion::process::clock::make_capability();
  auto const& d     = clock->descriptor();
  CHECK(d.name_ == "clock");
  CHECK(d.version_ == 1);
  CHECK(d.default_ == cap::call_default::run_again);
  CHECK(d.implementation_ == "real");
  CHECK_FALSE(d.input_schema_digest_.empty());
  CHECK_FALSE(d.output_schema_digest_.empty());
  CHECK_FALSE(d.limits_schema_digest_.empty());
  CHECK(cap::valid_name(d.name_));
}

TEST_CASE("clock returns the wall time and a monotonic reading, as value and record", "[process][clock]") {
  auto const clock  = centurion::process::clock::make_capability();
  auto const before = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());
  auto const first  = invoke(*clock, "{}", "{}");
  auto const second = invoke(*clock, "{}", "{}");
  auto const after  = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());

  auto const object = first->value_.root().get_object();
  REQUIRE(object.has_value());
  CHECK(object->size() == 2);
  auto const wall      = first->value_.root().at_key("wall_ms")->get<std::int64_t>();
  auto const monotonic = first->value_.root().at_key("monotonic_ms")->get<std::int64_t>();
  REQUIRE(wall.has_value());
  REQUIRE(monotonic.has_value());
  CHECK(*wall >= before.count());
  CHECK(*wall <= after.count());
  CHECK(*monotonic >= 0);
  CHECK(second->value_.root().at_key("monotonic_ms")->get<std::int64_t>().value() >= *monotonic);
  CHECK(json::minify(first->value_.root()).value() == json::minify(first->recorded_.root()).value());
}

TEST_CASE("clock refuses limits and input that are not {}", "[process][clock]") {
  auto const clock = centurion::process::clock::make_capability();
  auto const check = [&](std::string_view input, std::string_view limits, std::string_view code) {
    auto const result = invoke(*clock, input, limits);
    INFO(input << " / " << limits);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == code);
    CHECK_FALSE(result.error().retryable_);
  };
  check("{}", R"({"zone":"utc"})", "invalid_grant");
  check("{}", "[]", "invalid_grant");
  check(R"({"zone":"utc"})", "{}", "invalid_input");
  check("[]", "{}", "invalid_input");
  check("null", "{}", "invalid_input");
}
