// The model override of a live eval: a turn of a vendor with an override is made with the override's model
// and nothing else changed; any other turn is passed on as it is.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.capabilities.agent_capability;
import centurion.host.model_override;
import centurion.host.resume;
import centurion.capabilities.telemetry;
import centurion.capabilities.turn_capability;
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
  auto inner   = std::make_shared<recorder>(centurion::capabilities::turn_capability::make()->descriptor());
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
  auto inner    = std::make_shared<recorder>(centurion::capabilities::turn_capability::make()->descriptor());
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

namespace {

/// A capability that is not declared: it says nothing about who may call it.
class undeclared final : public cap::capability {
  cap::capability_descriptor _descriptor;

public:
  explicit undeclared(cap::capability_descriptor descriptor) : _descriptor(std::move(descriptor)) {
  }

  auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context, json::value, json::value) -> centurion::engine::async::task<cap::call_outcome> override {
    co_return std::unexpected(cap::capability_failure{.code_ = "unused", .message_ = "unused", .retryable_ = false});
  }
};

/// What a capability names as the implementation that answers @p input.
auto implementation_for(cap::capability const& capability, std::string_view input) -> std::string {
  auto const data = json::document::parse(input);
  REQUIRE(data);
  return capability.implementation_of(data->root());
}

/// The three wrappers over `agent.run`, and the capability itself, in the order a host stacks them.
auto wrapped_agents() -> std::vector<std::pair<std::string, std::shared_ptr<cap::capability>>> {
  auto out = std::vector<std::pair<std::string, std::shared_ptr<cap::capability>>>{};
  out.emplace_back("the capability itself", centurion::capabilities::agent_capability::make());
  out.emplace_back("observe", centurion::capabilities::telemetry::observe(centurion::capabilities::agent_capability::make()));
  out.emplace_back("model_override", centurion::host::model_override::wrap(centurion::capabilities::agent_capability::make(),
                                                                           {{"claude", "haiku"}}));
  auto options = centurion::engine::runtime::runtime_options{};
  options.capabilities_.push_back(centurion::capabilities::agent_capability::make());
  auto const installed = centurion::host::resume::install(
      options, {.engine_database_ = "unused.db", .store_file_ = std::nullopt, .identity_ = "unused", .agent_ = {}});
  REQUIRE(installed);
  out.emplace_back("resume", options.capabilities_.front());
  REQUIRE(centurion::capabilities::telemetry::observe_all(options.capabilities_));
  out.emplace_back("resume under observe", options.capabilities_.front());
  return out;
}

} // namespace

TEST_CASE("agent.run's effect row names the vendor's implementation through every wrapper",
          "[host][model_override][implementation]") {
  for (auto const& [wrapper, agent] : wrapped_agents()) {
    CAPTURE(wrapper);
    CHECK(implementation_for(*agent, R"({"vendor":"claude","contract":2})") == "agent.run/claude-headless@2");
    CHECK(implementation_for(*agent, R"({"vendor":"codex","contract":2})") == "agent.run/codex-exec@1");
    CHECK(implementation_for(*agent, R"({"prompt":"p"})") == "agent.run/claude-headless@1");
  }
}

TEST_CASE("a capability declared from outside answers for its implementation's name", "[host][model_override][implementation]") {
  auto       inner   = std::make_shared<recorder>(centurion::capabilities::agent_capability::make()->descriptor());
  auto const adapted = declared(inner);
  CHECK(implementation_for(*adapted, "{}") == inner->descriptor().implementation_);
  CHECK(implementation_for(*centurion::capabilities::telemetry::observe(adapted), "{}") == inner->descriptor().implementation_);
}

TEST_CASE("a wrapper over a capability that declares no admission refuses it", "[host][model_override][declared]") {
  auto const plain = std::make_shared<undeclared>(centurion::capabilities::turn_capability::make()->descriptor());
  {
    auto       list     = std::vector<std::shared_ptr<cap::capability>>{centurion::capabilities::turn_capability::make(), plain};
    auto const observed = centurion::capabilities::telemetry::observe_all(list);
    REQUIRE_FALSE(observed);
    CHECK(observed.error().contains("turn.call"));
    CHECK(observed.error().contains("declares no admission"));
    CHECK(list.back() == plain);
  }
  {
    auto options = centurion::engine::runtime::runtime_options{};
    options.capabilities_.push_back(plain);
    auto const installed = centurion::host::resume::install(
        options, {.engine_database_ = "unused.db", .store_file_ = std::nullopt, .identity_ = "unused", .agent_ = {}});
    REQUIRE_FALSE(installed);
    CHECK(installed.error().contains("declares no admission"));
  }
  CHECK_FALSE(centurion::capability::require_declared(plain));
  CHECK(centurion::capability::require_declared(declared(plain)));
}
