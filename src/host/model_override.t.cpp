// The model override of a live eval: a turn of a vendor with an override is made with the override's model
// and nothing else changed; any other turn is passed on as it is.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.host.model_override;
import centurion.host.turn_capability;
import centurion.store;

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

/// The double, declared as the capability it stands in for: open, because it enforces nothing.
auto declared(std::shared_ptr<cap::capability> inner) -> std::shared_ptr<centurion::capability::declared_capability> {
  return centurion::capability::declare(std::move(inner),
                                        centurion::capability::admission::open("a test double that enforces nothing"));
}

/// What the wrapped capability received when the wrapper was called with @p input.
auto received(std::map<std::string, std::string, std::less<>> models, std::string_view input) -> std::string {
  auto inner   = std::make_shared<recorder>(centurion::host::turn_capability::make()->descriptor());
  auto wrapped = centurion::host::model_override::wrap(declared(inner), std::move(models));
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

namespace {

namespace store = centurion::store;

auto models_of(std::map<std::string, std::string, std::less<>> vendors, std::map<std::string, std::string, std::less<>> old = {})
    -> store::start_models {
  auto out     = store::start_models{};
  out.vendors_ = std::move(vendors);
  out.models_  = std::move(old);
  return out;
}

auto applied(store::start_models const& models, std::string_view input) -> std::string {
  auto const data   = json::document::parse(input);
  auto const result = centurion::host::model_override::apply(models, data->root());
  return result ? json::minify(result->root()).value_or("") : std::string{input};
}

} // namespace

TEST_CASE("a start's model for an old model wins over its model for the vendor", "[host][model_override]") {
  auto const models = models_of({{"claude", "haiku"}}, {{"sonnet", "opus"}});
  CHECK(applied(models, R"({"vendor":"claude","model":"sonnet","effort":"low"})") ==
        R"({"vendor":"claude","model":"opus","effort":"low"})");
  CHECK(applied(models, R"({"vendor":"claude","model":"opus","effort":"low"})") ==
        R"({"vendor":"claude","model":"haiku","effort":"low"})");
  CHECK(applied(models_of({}, {{"sonnet", "opus"}}), R"({"vendor":"claude","model":"haiku"})") ==
        R"({"vendor":"claude","model":"haiku"})");
}

TEST_CASE("a call whose models cannot be read is refused before the capability sees it", "[host][model_override]") {
  auto inner    = std::make_shared<recorder>(centurion::host::turn_capability::make()->descriptor());
  auto wrapped  = centurion::host::model_override::wrap_chosen(declared(inner), [](cap::capability_context const&) {
    return std::expected<std::optional<store::start_models>, std::string>{std::unexpected(std::string{"unreadable"})};
  });
  auto data     = json::document::parse(R"({"vendor":"claude","model":"sonnet"})");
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
  REQUIRE_FALSE(outcome->has_value());
  CHECK(outcome->error().code_ == "start_choices_unavailable");
  CHECK(inner->inputs_.empty());
}
