/**
 * @file
 * @brief Defines the reviewed model identities and capability facts trusted by Centurion.
 *
 * Qualification compares provider discovery only against this closed manifest; adapter profiles and registry
 * generations therefore derive from explicit reviewed evidence rather than provider self-description alone.
 * @see centurion.daemon.model:qualification
 * @see centurion.daemon.model:compatibility_contract
 */
export module centurion.daemon.model:reviewed_manifest;

import std;

namespace centurion::daemon {

/** @brief Review state assigned to one exact discovered model identity. */
export enum class reviewed_model_classification {
  supported,     /**< Fixture-proven and eligible for later trusted-registry compilation. */
  unsupported,   /**< Reviewed as ineligible for interactive chat. */
  retired,       /**< Retained only for historical provenance. */
  inventory_only /**< Discovery evidence without execution trust. */
};

/** @brief Reviewed interactive modality of one exact model identity. */
export enum class reviewed_model_modality {
  text_chat, /**< Candidate interactive text-chat identity. */
  image      /**< Image identity outside the interactive-chat profile. */
};

/** @brief Tri-state reviewed capability fact that does not manufacture trust for pending rows. */
export enum class reviewed_capability_fact {
  not_reviewed, /**< No compatibility corpus has established this capability. */
  supported,    /**< The executable compatibility corpus established this capability. */
  unsupported   /**< Review established that the capability is unavailable. */
};

/** @brief Review record for one case-sensitive provider/model identity. */
export struct reviewed_model_manifest_entry {
  std::string_view              provider_;            /**< Exact discovery provider. */
  std::string_view              model_;               /**< Exact discovery model. */
  std::string_view              adapter_profile_;     /**< Compiled adapter profile, empty when non-executable. */
  reviewed_model_classification classification_;      /**< Explicit execution-trust classification. */
  reviewed_model_modality       modality_;            /**< Reviewed interactive modality. */
  reviewed_capability_fact      streaming_;           /**< Reviewed streaming-chat capability. */
  reviewed_capability_fact      tool_calls_;          /**< Reviewed tool-call capability. */
  reviewed_capability_fact      structured_output_;   /**< Reviewed structured-output capability. */
  std::uint32_t                 context_limit_;       /**< Reviewed maximum context tokens; zero when not reviewed. */
  std::uint32_t                 output_limit_;        /**< Reviewed maximum output tokens; zero when not reviewed. */
  std::string_view              family_;              /**< Stable reviewed display and compatibility family. */
  std::uint32_t                 priority_;            /**< Stable numeric Auto ordering fact. */
  std::uint32_t                 entry_version_;       /**< Version of this exact reviewed entry. */
  std::uint32_t                 registry_generation_; /**< Deterministic compiled registry generation. */
  std::string_view              reason_;              /**< Stable reviewed classification reason. */
  std::string_view              provenance_;          /**< Stable source catalog provenance. */
};

/** @brief Deterministic registry generation for this exact compiled manifest. */
export inline constexpr std::uint32_t reviewed_model_registry_generation = 1U;

/**
 * @brief Canonical source of the frozen 34-identity evidence catalog.
 * @note The digest covers byte-sorted `provider<TAB>model<LF>` records from the authenticated `/v1/models` response.
 */
export inline constexpr std::string_view reviewed_model_manifest_provenance =
    "cliproxyapi-v1-models-2026-07-17-sha256-1f832fc5bf189c1f3d34e7638f3c43096fa96d6a76324f7c7aecce543ab8cfff";

/**
 * @brief Construct an inventory-only text-chat manifest entry.
 * @param provider Exact discovery provider.
 * @param model Exact discovery model.
 * @param family Stable reviewed family.
 * @param priority Stable Auto ordering value.
 * @return A non-executable reviewed manifest entry.
 */
constexpr auto pending_chat(std::string_view provider, std::string_view model, std::string_view family, std::uint32_t priority)
    -> reviewed_model_manifest_entry {
  using enum reviewed_capability_fact;
  return {.provider_            = provider,
          .model_               = model,
          .adapter_profile_     = {},
          .classification_      = reviewed_model_classification::inventory_only,
          .modality_            = reviewed_model_modality::text_chat,
          .streaming_           = not_reviewed,
          .tool_calls_          = not_reviewed,
          .structured_output_   = not_reviewed,
          .context_limit_       = 0U,
          .output_limit_        = 0U,
          .family_              = family,
          .priority_            = priority,
          .entry_version_       = 1U,
          .registry_generation_ = reviewed_model_registry_generation,
          .reason_              = "compatibility_fixtures_pending",
          .provenance_          = reviewed_model_manifest_provenance};
}

/**
 * @brief Construct a fixture-qualified text-chat manifest entry.
 * @param provider Exact discovery provider.
 * @param model Exact discovery model.
 * @param adapter_profile Compiled adapter that implements the reviewed contract.
 * @param family Stable reviewed family.
 * @param priority Stable Auto ordering value.
 * @return An executable reviewed manifest entry.
 */
constexpr auto supported_chat(std::string_view provider, std::string_view model, std::string_view adapter_profile,
                              std::string_view family, std::uint32_t priority) -> reviewed_model_manifest_entry {
  using enum reviewed_capability_fact;
  return {.provider_            = provider,
          .model_               = model,
          .adapter_profile_     = adapter_profile,
          .classification_      = reviewed_model_classification::supported,
          .modality_            = reviewed_model_modality::text_chat,
          .streaming_           = supported,
          .tool_calls_          = supported,
          .structured_output_   = supported,
          .context_limit_       = 128U * 1024U,
          .output_limit_        = 8U * 1024U,
          .family_              = family,
          .priority_            = priority,
          .entry_version_       = 1U,
          .registry_generation_ = reviewed_model_registry_generation,
          .reason_              = "compatibility_contract_passed",
          .provenance_          = reviewed_model_manifest_provenance};
}

/**
 * @brief Construct a reviewed image entry excluded from interactive chat.
 * @param provider Exact discovery provider.
 * @param model Exact discovery model.
 * @param family Stable reviewed family.
 * @param priority Stable Auto ordering value.
 * @return A non-executable image manifest entry.
 */
constexpr auto unsupported_image(std::string_view provider, std::string_view model, std::string_view family,
                                 std::uint32_t priority) -> reviewed_model_manifest_entry {
  using enum reviewed_capability_fact;
  return {.provider_            = provider,
          .model_               = model,
          .adapter_profile_     = {},
          .classification_      = reviewed_model_classification::unsupported,
          .modality_            = reviewed_model_modality::image,
          .streaming_           = unsupported,
          .tool_calls_          = unsupported,
          .structured_output_   = unsupported,
          .context_limit_       = 0U,
          .output_limit_        = 0U,
          .family_              = family,
          .priority_            = priority,
          .entry_version_       = 1U,
          .registry_generation_ = reviewed_model_registry_generation,
          .reason_              = "unsupported_image_modality",
          .provenance_          = reviewed_model_manifest_provenance};
}

/**
 * @brief Frozen reviewed manifest for the authenticated 2026-07-17 development catalog.
 * @note Inventory-only rows carry explicit non-trusting facts: no adapter, no reviewed capabilities, and zero limits.
 */
export inline constexpr std::array reviewed_model_manifest{
    pending_chat("openai", "codex-auto-review", "codex", 1'000U),
    pending_chat("openai", "gpt-5.3-codex-spark", "gpt-5.3-codex", 1'010U),
    supported_chat("openai", "gpt-5.4", "openai-chat-completions-v1", "gpt-5.4", 20U),
    supported_chat("openai", "gpt-5.4-mini", "openai-chat-completions-v1", "gpt-5.4", 10U),
    supported_chat("openai", "gpt-5.5", "openai-chat-completions-v1", "gpt-5.5", 30U),
    pending_chat("openai", "gpt-5.6-luna", "gpt-5.6", 1'020U),
    pending_chat("openai", "gpt-5.6-sol", "gpt-5.6", 1'030U),
    pending_chat("openai", "gpt-5.6-terra", "gpt-5.6", 1'040U),
    unsupported_image("openai", "gpt-image-1.5", "gpt-image", 2'000U),
    unsupported_image("openai", "gpt-image-2", "gpt-image", 2'010U),
    pending_chat("anthropic", "claude-3-5-haiku-20241022", "claude-3.5-haiku", 1'100U),
    pending_chat("anthropic", "claude-3-7-sonnet-20250219", "claude-3.7-sonnet", 1'110U),
    pending_chat("anthropic", "claude-fable-5", "claude-fable-5", 1'120U),
    pending_chat("anthropic", "claude-haiku-4-5-20251001", "claude-4.5-haiku", 1'130U),
    pending_chat("anthropic", "claude-opus-4-1-20250805", "claude-4.1-opus", 1'140U),
    pending_chat("anthropic", "claude-opus-4-20250514", "claude-4-opus", 1'150U),
    pending_chat("anthropic", "claude-opus-4-5-20251101", "claude-4.5-opus", 1'160U),
    supported_chat("anthropic", "claude-opus-4-6", "anthropic-via-openai-chat-completions-v1", "claude-4.6-opus", 40U),
    pending_chat("anthropic", "claude-opus-4-7", "claude-4.7-opus", 1'170U),
    pending_chat("anthropic", "claude-opus-4-8", "claude-4.8-opus", 1'180U),
    pending_chat("anthropic", "claude-sonnet-4-20250514", "claude-4-sonnet", 1'190U),
    pending_chat("anthropic", "claude-sonnet-4-5-20250929", "claude-4.5-sonnet", 1'200U),
    pending_chat("anthropic", "claude-sonnet-5", "claude-5-sonnet", 1'210U),
    pending_chat("antigravity", "claude-opus-4-6-thinking", "claude-4.6-opus", 1'300U),
    pending_chat("antigravity", "claude-sonnet-4-6", "claude-4.6-sonnet", 1'310U),
    supported_chat("antigravity", "gemini-3-flash", "antigravity-via-openai-chat-completions-v1", "gemini-3-flash", 50U),
    pending_chat("antigravity", "gemini-3-flash-agent", "gemini-3-flash", 1'320U),
    unsupported_image("antigravity", "gemini-3.1-flash-image", "gemini-3.1-flash", 2'100U),
    pending_chat("antigravity", "gemini-3.1-flash-lite", "gemini-3.1-flash", 1'330U),
    pending_chat("antigravity", "gemini-3.1-pro-low", "gemini-3.1-pro", 1'340U),
    pending_chat("antigravity", "gemini-3.5-flash-extra-low", "gemini-3.5-flash", 1'350U),
    pending_chat("antigravity", "gemini-3.5-flash-low", "gemini-3.5-flash", 1'360U),
    pending_chat("antigravity", "gemini-pro-agent", "gemini-pro", 1'370U),
    pending_chat("antigravity", "gpt-oss-120b-medium", "gpt-oss-120b", 1'380U),
};

} // namespace centurion::daemon
