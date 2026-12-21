// The Codex cost estimate: the pinned table, the formula, the sign-in a line names and the billing it decides.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capabilities.agent_contract;
import centurion.capabilities.codex_cost;

namespace {

namespace cost     = centurion::capabilities::codex_cost;
namespace contract = centurion::capabilities::agent_contract;

auto counts(std::uint64_t input, std::uint64_t cached, std::uint64_t written, std::uint64_t output) -> contract::usage_counts {
  return {.input_tokens_ = input, .output_tokens_ = output, .cache_read_tokens_ = cached, .cache_write_tokens_ = written};
}

} // namespace

TEST_CASE("the pinned table names the models of the list and the day it was read", "[codex-cost]") {
  for (auto const* model : {"gpt-6.3-astra", "gpt-6.2-astra", "gpt-6-astra", "gpt-6.2-sol", "gpt-6.1-sol", "gpt-6.1-terra",
                            "gpt-6-luna", "gpt-5.5", "gpt-5.4", "gpt-5.4-mini"}) {
    CAPTURE(model);
    auto const price = cost::pinned_price(model);
    REQUIRE(price);
    CHECK(price->as_of_ == "2026-12-21");
    CHECK(price->cached_input_ < price->input_);
    CHECK(price->output_ > price->input_);
  }
  auto const luna = cost::pinned_price("gpt-6-luna");
  CHECK(luna->input_ == 0.10);
  CHECK(luna->cached_input_ == 0.01);
  CHECK(luna->output_ == 0.50);
  // Shut down, or on no OpenAI page: unpriced.
  for (auto const* model : {"gpt-5", "gpt-5-mini", "gpt-6.3-terra", "", "GPT-6-LUNA"}) {
    CAPTURE(model);
    CHECK_FALSE(cost::pinned_price(model));
  }
}

TEST_CASE("the estimate prices uncached, cached, written and output tokens apart", "[codex-cost]") {
  auto const rates = cost::rates{.input_ = 2.0, .cached_input_ = 0.5, .output_ = 10.0, .as_of_ = "x"};
  // (1000 - 400 - 100) at 2.00, 400 at 0.50, 100 at 2.50 and 200 output at 10.00, per million.
  CHECK(cost::estimate_usd(rates, counts(1000, 400, 100, 200)) ==
        Catch::Approx((500 * 2.0 + 400 * 0.5 + 100 * 2.5 + 200 * 10.0) / 1e6));
  // A count not reported is 0; cached and written beyond the input never make the uncached part negative.
  CHECK(cost::estimate_usd(rates, contract::usage_counts{}) == 0.0);
  CHECK(cost::estimate_usd(rates, counts(100, 300, 0, 0)) == Catch::Approx(300 * 0.5 / 1e6));
}

TEST_CASE("the first line of the login status names the sign-in", "[codex-cost]") {
  CHECK(cost::sign_in_of("Logged in using ChatGPT") == cost::sign_in::subscription);
  CHECK(cost::sign_in_of("logged in using chatgpt (Plus)") == cost::sign_in::subscription);
  CHECK(cost::sign_in_of("Logged in using an API key - sk-proj-***abcd") == cost::sign_in::api);
  CHECK(cost::sign_in_of("Not logged in") == cost::sign_in::api);
  CHECK(cost::sign_in_of("") == cost::sign_in::api);
}

TEST_CASE("billing follows the sign-in, then the table, then the configuration", "[codex-cost]") {
  auto       configured = cost::settings{};
  auto const used       = std::optional{counts(1'000'000, 0, 0, 1'000'000)};

  auto const plan = cost::bill(configured, cost::sign_in::subscription, "gpt-6-luna", used);
  CHECK(plan.billing_ == "subscription");
  CHECK(plan.cost_usd_ == std::optional{0.0});
  // A plan is not billed per token, so even a model the table lacks is a subscription.
  CHECK(cost::bill(configured, cost::sign_in::subscription, "gpt-9", used).billing_ == "subscription");

  auto const priced = cost::bill(configured, cost::sign_in::api, "gpt-6-luna", used);
  CHECK(priced.billing_ == "codex_list_price_estimate");
  REQUIRE(priced.cost_usd_);
  CHECK(*priced.cost_usd_ == Catch::Approx(0.60));

  auto const unpriced = cost::bill(configured, cost::sign_in::api, "gpt-9", used);
  CHECK(unpriced.billing_ == "codex_unpriced");
  CHECK_FALSE(unpriced.cost_usd_);

  configured.prices_["gpt-9"]      = cost::rates{.input_ = 1.0, .cached_input_ = 0.1, .output_ = 3.0, .as_of_ = "2027-01-02"};
  configured.prices_["gpt-6-luna"] = cost::rates{.input_ = 4.0, .cached_input_ = 0.1, .output_ = 4.0, .as_of_ = "2027-01-02"};
  CHECK(cost::bill(configured, cost::sign_in::api, "gpt-9", used).cost_usd_ == std::optional{4.0});
  CHECK(cost::bill(configured, cost::sign_in::api, "gpt-6-luna", used).cost_usd_ == std::optional{8.0});

  // A call that reported no usage has no cost, whatever the model.
  auto const none = cost::bill(configured, cost::sign_in::api, "gpt-9", std::nullopt);
  CHECK(none.billing_ == "codex_list_price_estimate");
  CHECK_FALSE(none.cost_usd_);
}
