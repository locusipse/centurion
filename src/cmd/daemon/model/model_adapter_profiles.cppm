/**
 * @file
 * @brief Defines compiled provider-adapter profiles for qualified model routes.
 *
 * Profiles bind reviewed compatibility evidence to provider-neutral request construction and response decoding so a
 * frozen route can be executed without rereading mutable discovery state.
 * @see centurion.daemon.model:compatibility_contract
 * @see centurion.model
 */
export module centurion.daemon.model:adapter_profiles;

import :compatibility_contract;
import centurion.model;
import std;

namespace centurion::daemon {

/** @brief Compiled request/response behavior owned by one reviewed provider adapter. */
export struct compiled_adapter_profile {
  std::string_view name_;                          /**< Stable allowlisted adapter name. */
  std::string_view provider_;                      /**< Exact discovery provider using the profile. */
  bool             openai_compatible_transport_{}; /**< Whether the provider-neutral transport is reviewed for reuse. */
  bool             streaming_chat_{};              /**< Whether streaming chat is compiled and reviewed. */
  bool             tool_calls_{};                  /**< Whether normalized tool calls are compiled and reviewed. */
  bool             structured_output_{};           /**< Whether structured output is compiled and reviewed. */
};

/** @brief Exact initial compiled provider adapter set accepted by ADR-0025. */
export inline constexpr std::array compiled_adapter_profiles{
    compiled_adapter_profile{"openai-chat-completions-v1", "openai", true, true, true, true},
    compiled_adapter_profile{"anthropic-via-openai-chat-completions-v1", "anthropic", true, true, true, true},
    compiled_adapter_profile{"antigravity-via-openai-chat-completions-v1", "antigravity", true, true, true, true},
};

/**
 * @brief Resolve one exact compiled adapter without provider or family inference.
 * @param adapter Stable registry adapter name.
 * @return Exact compiled profile, or empty for an unknown adapter.
 */
export constexpr auto compiled_adapter_profile_for(std::string_view adapter) -> std::optional<compiled_adapter_profile> {
  const auto found = std::ranges::find(compiled_adapter_profiles, adapter, &compiled_adapter_profile::name_);
  return found == compiled_adapter_profiles.end() ? std::nullopt : std::optional{*found};
}

/**
 * @brief Validate one provider-reported response identity against its exact reviewed fixture.
 * @param adapter Exact compiled adapter frozen in route provenance.
 * @param provider Exact provider frozen in route provenance.
 * @param requested Exact requested model frozen in route provenance.
 * @param reported Provider-reported terminal response identity.
 * @return Exact or enumerated immutable-fixture match; false for every unknown or inferred form.
 */
export constexpr auto validate_reported_model_identity(std::string_view adapter, std::string_view provider,
                                                       std::string_view requested, std::string_view reported) -> bool {
  const auto profile = compiled_adapter_profile_for(adapter);
  if (!profile || profile->provider_ != provider || reported.empty())
    return false;
  const auto fixture = std::ranges::find_if(model_compatibility_fixtures, [&](const auto& candidate) {
    return candidate.adapter_profile_ == adapter && candidate.provider_ == provider && candidate.model_ == requested;
  });
  return fixture != model_compatibility_fixtures.end() &&
         match_reported_identity(*fixture, reported) != reported_identity_match::mismatch;
}

/**
 * @brief Decide whether an Auto turn may move to its next frozen identity.
 * @param automatic Whether the durable selection mode is Auto.
 * @param failure Provider-neutral classified failure.
 * @param recovery Provider-neutral retry/failover hint.
 * @param known_pre_effect True only when dispatch is proven not to have reached the provider.
 * @return True only for ADR-0026's accepted availability failure classes.
 */
export constexpr auto cross_identity_fallback_allowed(bool automatic, model::failure_class failure, model::recovery_hint recovery,
                                                      bool known_pre_effect) -> bool {
  if (!automatic)
    return false;
  using enum model::failure_class;
  if (failure == quota_exhausted || failure == unavailable)
    return true;
  if (failure == rate_limited)
    return recovery == model::recovery_hint::policy_rate_limit;
  return failure == transport && known_pre_effect;
}

} // namespace centurion::daemon
