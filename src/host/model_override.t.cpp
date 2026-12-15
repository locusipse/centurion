// The model override of a live eval (ADR-0125 section 4): a turn of a vendor with an override is made with the override's model
// and nothing else changed; any other turn is passed on as it is.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.host.model_override;
import centurion.host.turn_capability;

namespace {

namespace cap  = centurion::engine::capability;
namespace json = centurion::engine::json;

/// A `turn.call` that records the input it was called with.
class recorder final : public cap::capability {
  cap::capability_descriptor _descriptor;

public:
  std::vector<std::string> inputs_;

  explicit recorder(cap::capability_descriptor descriptor) : _descriptor(std::move(descriptor)) {
  }

  auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context, json::value input, json::value)
      -> centurion::engine::async::task<cap::call_outcome> override {
    inputs_.push_back(json::minify(input).value_or(""));
    auto value    = json::document::parse("{}");
    auto recorded = json::document::parse("{}");
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

/// What the wrapped capability received when the wrapper was called with @p input.
auto received(std::map<std::string, std::string, std::less<>> models, std::string_view input) -> std::string {
  auto inner   = std::make_shared<recorder>(centurion::host::turn_capability::make()->descriptor());
  auto wrapped = centurion::host::model_override::wrap(inner, std::move(models));
  CHECK(wrapped->descriptor().name_ == "turn.call");
  auto data     = json::document::parse(input);
  auto limits   = json::document::parse("{}");
  auto executor = centurion::engine::async::thread_executor{};
  auto scope    = centurion::engine::async::task_scope{executor};
  auto outcome  = std::optional<cap::call_outcome>{};
  auto run      = [&]() -> centurion::engine::async::task<void> {
    outcome = co_await wrapped->call(cap::capability_context{}, data->root(), limits->root());
  };
  REQUIRE(scope.spawn(run()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
  REQUIRE(inner->inputs_.size() == 1);
  return inner->inputs_.front();
}

} // namespace

TEST_CASE("a turn of a vendor with an override is made with its model, and nothing else about it changes",
          "[host][model_override]") {
  CHECK(received({{"claude", "haiku"}}, R"({"vendor":"claude","model":"sonnet","effort":"low","deadline_ms":1000})") ==
        R"({"vendor":"claude","model":"haiku","effort":"low","deadline_ms":1000})");
}

TEST_CASE("a turn of another vendor, or with no vendor, is passed on as it is", "[host][model_override]") {
  auto const codex = std::string_view{R"({"vendor":"codex","model":"gpt-6.2-astra","effort":"low"})"};
  CHECK(received({{"claude", "haiku"}}, codex) == codex);
  auto const none = std::string_view{R"({"model":"sonnet"})"};
  CHECK(received({{"claude", "haiku"}}, none) == none);
  CHECK(received({}, R"({"vendor":"claude","model":"sonnet"})") == R"({"vendor":"claude","model":"sonnet"})");
}
