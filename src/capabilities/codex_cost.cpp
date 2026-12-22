/// @file
/// @brief Implements the Codex cost estimate.
module centurion.capabilities.codex_cost;

import std;
import centurion.capabilities.agent_contract;

namespace centurion::capabilities::codex_cost {

namespace {

// OpenAI's Standard tier, Short context rates in US dollars per million tokens, from
// https://developers.openai.com/api/docs/pricing, read on 2026-12-21. Models that page does not list (gpt-5, gpt-5-mini and
// the test model gpt-6.3-terra) are left out and stay unpriced.
constexpr auto as_of = std::string_view{"2026-12-21"};

struct entry {
  std::string_view model_;
  double           input_;
  double           cached_input_;
  double           output_;
};

constexpr auto table = std::array{entry{"gpt-6.3-astra", 8.00, 0.40, 40.00}, entry{"gpt-6.2-astra", 8.00, 0.40, 40.00},
                                  entry{"gpt-6-astra", 10.00, 1.00, 50.00},  entry{"gpt-6.2-sol", 2.00, 0.10, 10.00},
                                  entry{"gpt-6.1-sol", 2.00, 0.10, 10.00},   entry{"gpt-6.1-terra", 1.00, 0.05, 5.00},
                                  entry{"gpt-6-luna", 0.10, 0.01, 0.50},     entry{"gpt-5.5", 5.00, 0.50, 30.00},
                                  entry{"gpt-5.4", 2.50, 0.25, 15.00},       entry{"gpt-5.4-mini", 0.75, 0.075, 4.50}};

/// What writing to the cache costs, as a multiple of the input rate.
constexpr auto cache_write_multiple = 1.25;

} // namespace

auto pinned_price(std::string_view model) -> std::optional<rates> {
  for (auto const& each : table) {
    if (each.model_ == model) {
      return rates{
          .input_ = each.input_, .cached_input_ = each.cached_input_, .output_ = each.output_, .as_of_ = std::string{as_of}};
    }
  }
  return std::nullopt;
}

auto price_of(settings const& configured, std::string_view model) -> std::optional<rates> {
  if (auto const found = configured.prices_.find(model); found != configured.prices_.end()) {
    return found->second;
  }
  return pinned_price(model);
}

auto estimate_usd(rates const& price, agent_contract::usage_counts const& counts) -> double {
  auto const     input    = static_cast<double>(counts.input_tokens_.value_or(0));
  auto const     cached   = static_cast<double>(counts.cache_read_tokens_.value_or(0));
  auto const     written  = static_cast<double>(counts.cache_write_tokens_.value_or(0));
  auto const     output   = static_cast<double>(counts.output_tokens_.value_or(0));
  auto const     uncached = std::max(0.0, input - cached - written);
  constexpr auto million  = 1'000'000.0;
  return (uncached * price.input_ + cached * price.cached_input_ + written * price.input_ * cache_write_multiple +
          output * price.output_) /
         million;
}

auto sign_in_of(std::string_view first_line) -> sign_in {
  auto lowered = std::string{first_line.substr(0, 256)};
  std::ranges::transform(lowered, lowered.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return lowered.contains("chatgpt") ? sign_in::subscription : sign_in::api;
}

auto bill(settings const& configured, sign_in how, std::string_view model,
          std::optional<agent_contract::usage_counts> const& counts) -> agent_contract::billing_note {
  if (how == sign_in::subscription) {
    return agent_contract::billing_note{.billing_ = std::string{subscription}, .cost_usd_ = 0.0};
  }
  auto const price = price_of(configured, model);
  if (!price) {
    return agent_contract::billing_note{.billing_ = std::string{unpriced}, .cost_usd_ = std::nullopt};
  }
  return agent_contract::billing_note{.billing_  = std::string{list_price_estimate},
                                      .cost_usd_ = counts ? std::optional{estimate_usd(*price, *counts)} : std::nullopt};
}

} // namespace centurion::capabilities::codex_cost
