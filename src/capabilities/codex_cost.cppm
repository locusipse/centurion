/// @file
/// @brief What a Codex call cost, as an estimate: OpenAI's list prices for the Codex models, how a call is billed, and the
/// sign-in that decides it.
///
/// `codex exec --json` reports tokens and no cost. A call signed in with a ChatGPT plan is not billed per token
/// (`subscription`, cost 0). Any other call is priced from a pinned table of OpenAI's Standard tier, Short context rates
/// (`codex_list_price_estimate`), or has no cost when its model is not in the table (`codex_unpriced`). The estimate is a
/// lower bound: OpenAI's Long context rate applies per request above 272,000 input tokens, and a call's usage sums every
/// request, so it cannot be applied. `config.toml` can override a model's rates or add a model.
export module centurion.capabilities.codex_cost;

import std;
import centurion.capabilities.agent_contract;

namespace centurion::capabilities::codex_cost {

/// Billed per token and estimated from the list prices.
export inline constexpr std::string_view list_price_estimate = "codex_list_price_estimate";
/// Billed per token, but the model has no rates: no cost.
export inline constexpr std::string_view unpriced = "codex_unpriced";
/// Signed in with a ChatGPT plan: not billed per token, a cost of 0.
export inline constexpr std::string_view subscription = "subscription";

/// One model's rates in US dollars per million tokens.
export struct rates {
  double      input_{};        ///< Input tokens that were not cached.
  double      cached_input_{}; ///< Input tokens served from the cache.
  double      output_{};       ///< Output tokens, reasoning included.
  std::string as_of_;          ///< The day the rates were taken, `YYYY-MM-DD`.
};

/// How the call is signed in.
export enum class sign_in : std::uint8_t {
  api,          ///< An API key, or anything that is not a ChatGPT plan: billed per token.
  subscription, ///< A ChatGPT plan: not billed per token.
};

/// What `config.toml` says about Codex cost.
export struct settings {
  std::map<std::string, rates, std::less<>> prices_;  ///< `[codex_price."MODEL"]`: replaces or adds a model's rates.
  std::optional<sign_in>                    billing_; ///< `[codex] billing`: skips the sign-in check when set.
};

/// The pinned rates of @p model.
/// @param model A Codex model name.
/// @return Its rates, or nothing when the table lacks it.
export [[nodiscard]] auto pinned_price(std::string_view model) -> std::optional<rates>;

/// The rates that apply to @p model: the configuration's, else the pinned table's.
/// @param configured The settings from `config.toml`.
/// @param model A Codex model name.
/// @return Its rates, or nothing.
export [[nodiscard]] auto price_of(settings const& configured, std::string_view model) -> std::optional<rates>;

/// The estimated cost of @p counts at @p price: `(input - cached - cache_write) * input + cached * cached_input +
/// cache_write * input * 1.25 + output * output`, per million tokens. A count the vendor did not report is 0, and the
/// uncached part never goes below 0.
/// @param price The model's rates.
/// @param counts The call's usage.
/// @return US dollars.
export [[nodiscard]] auto estimate_usd(rates const& price, agent_contract::usage_counts const& counts) -> double;

/// What the first line of `codex login status` says: `subscription` when it names ChatGPT, else `api`. Nothing else of the
/// text is kept.
/// @param first_line The first line of the command's output.
/// @return The sign-in.
export [[nodiscard]] auto sign_in_of(std::string_view first_line) -> sign_in;

/// Decides a call's billing and cost.
/// @param configured The settings from `config.toml`.
/// @param how How the call was signed in.
/// @param model The model the call used.
/// @param counts The call's usage, when it reported any.
/// @return The billing and the cost.
export [[nodiscard]] auto bill(settings const& configured, sign_in how, std::string_view model,
                               std::optional<agent_contract::usage_counts> const& counts) -> agent_contract::billing_note;

} // namespace centurion::capabilities::codex_cost
