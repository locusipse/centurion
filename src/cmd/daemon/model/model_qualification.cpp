/**
 * @file
 * @brief Implements exact model discovery qualification and route generation.
 *
 * Provider inventory is normalized, matched against the reviewed manifest and compatibility evidence, then compiled
 * into deterministic qualified candidates that the durable registry can publish.
 * @see centurion.daemon.model:qualification
 * @see centurion.daemon.model:reviewed_manifest
 */
module centurion.daemon.model;

import centurion.crypto;
import etc.json;
import :adapter_profiles;
import :compatibility_contract;
import :reviewed_manifest;
import std;

namespace centurion::daemon {
namespace {

constexpr auto maximum_catalog_entries = std::size_t{4096};
constexpr auto preferred_provider      = std::string_view{"openai"};
constexpr auto preferred_model         = std::string_view{"gpt-5.4-mini"};

struct inventory_identity {
  std::string provider_;
  std::string model_;
};

auto canonical_component(std::string_view value) -> std::string {
  return std::format("{}:{}", value.size(), value);
}

auto capability_name(reviewed_capability_fact value) -> std::string_view {
  switch (value) {
  case reviewed_capability_fact::not_reviewed:
    return "not_reviewed";
  case reviewed_capability_fact::supported:
    return "supported";
  case reviewed_capability_fact::unsupported:
    return "unsupported";
  }
  std::unreachable();
}

auto classification_name(reviewed_model_classification value) -> std::string_view {
  switch (value) {
  case reviewed_model_classification::supported:
    return "supported";
  case reviewed_model_classification::unsupported:
    return "unsupported";
  case reviewed_model_classification::retired:
    return "retired";
  case reviewed_model_classification::inventory_only:
    return "inventory_only";
  }
  std::unreachable();
}

auto modality_name(reviewed_model_modality value) -> std::string_view {
  return value == reviewed_model_modality::text_chat ? "text_chat" : "image";
}

auto capability_review(reviewed_capability_fact value) -> store::model_capability_review {
  switch (value) {
  case reviewed_capability_fact::not_reviewed:
    return store::model_capability_review::not_reviewed;
  case reviewed_capability_fact::supported:
    return store::model_capability_review::supported;
  case reviewed_capability_fact::unsupported:
    return store::model_capability_review::unsupported;
  }
  std::unreachable();
}

auto manifest_canonical_bytes(std::span<const reviewed_model_manifest_entry> manifest) -> std::string {
  std::string canonical;
  canonical += canonical_component("centurion-reviewed-model-manifest-v1");
  canonical += canonical_component(std::to_string(manifest.size()));
  for (const auto& entry : manifest) {
    for (const auto value :
         std::array{entry.provider_, entry.model_, entry.adapter_profile_, classification_name(entry.classification_),
                    modality_name(entry.modality_), capability_name(entry.streaming_), capability_name(entry.tool_calls_),
                    capability_name(entry.structured_output_), entry.family_, entry.reason_, entry.provenance_})
      canonical += canonical_component(value);
    canonical += canonical_component(std::to_string(entry.context_limit_));
    canonical += canonical_component(std::to_string(entry.output_limit_));
    canonical += canonical_component(std::to_string(entry.priority_));
    canonical += canonical_component(std::to_string(entry.entry_version_));
    canonical += canonical_component(std::to_string(entry.registry_generation_));
  }
  return canonical;
}

auto deterministic_registry_entry_id(std::string_view generation, const reviewed_model_manifest_entry& entry) -> std::string {
  const auto digest =
      crypto::sha256_hex(canonical_component(generation) + canonical_component(entry.provider_) +
                         canonical_component(entry.model_) + canonical_component(std::to_string(entry.entry_version_)));
  return std::format("019d{}-{}-7{}-8{}-{}", digest.substr(0, 4), digest.substr(4, 4), digest.substr(8, 3), digest.substr(11, 3),
                     digest.substr(14, 12));
}

auto seed_canonical_bytes(const store::model_registry_entry& entry) -> std::string {
  std::string canonical;
  for (const auto value : std::array{
           std::string_view("centurion-reviewed-model-seed-v1"), std::string_view(entry.registry_generation_),
           std::string_view(entry.entry_version_), std::string_view(entry.provider_), std::string_view(entry.model_),
           std::string_view(entry.endpoint_adapter_), entry.streaming_chat_ ? std::string_view("1") : std::string_view("0"),
           entry.tool_calls_ ? std::string_view("1") : std::string_view("0"),
           entry.structured_output_ ? std::string_view("1") : std::string_view("0"),
           entry.streaming_review_ == store::model_capability_review::supported     ? std::string_view("supported")
           : entry.streaming_review_ == store::model_capability_review::unsupported ? std::string_view("unsupported")
                                                                                    : std::string_view("not_reviewed"),
           entry.tool_calls_review_ == store::model_capability_review::supported     ? std::string_view("supported")
           : entry.tool_calls_review_ == store::model_capability_review::unsupported ? std::string_view("unsupported")
                                                                                     : std::string_view("not_reviewed"),
           entry.structured_output_review_ == store::model_capability_review::supported     ? std::string_view("supported")
           : entry.structured_output_review_ == store::model_capability_review::unsupported ? std::string_view("unsupported")
                                                                                            : std::string_view("not_reviewed"),
           entry.status_ == store::model_registry_status::active ? std::string_view("active") : std::string_view("retired"),
           entry.chat_support_status_ == store::model_chat_support::supported ? std::string_view("supported")
                                                                              : std::string_view("unsupported"),
           entry.interaction_mode_ == store::model_interaction_mode::text_chat ? std::string_view("text_chat")
                                                                               : std::string_view("image"),
           std::string_view(entry.model_family_), std::string_view(entry.support_reason_)})
    canonical += canonical_component(value);
  canonical += canonical_component(entry.context_limit_ ? std::to_string(*entry.context_limit_) : "null");
  canonical += canonical_component(entry.output_limit_ ? std::to_string(*entry.output_limit_) : "null");
  canonical += canonical_component(std::to_string(entry.priority_));
  return canonical;
}

auto compile_seed(const reviewed_model_manifest_entry& reviewed, std::string_view generation, store::timestamp created_at)
    -> store::model_registry_entry {
  const auto supported = reviewed.classification_ == reviewed_model_classification::supported;
  const auto image     = reviewed.modality_ == reviewed_model_modality::image;
  auto       entry     = store::model_registry_entry{
      .id_                       = deterministic_registry_entry_id(generation, reviewed),
      .provider_                 = std::string(reviewed.provider_),
      .model_                    = std::string(reviewed.model_),
      .registry_generation_      = std::string(generation),
      .entry_version_            = std::to_string(reviewed.entry_version_),
      .endpoint_adapter_         = supported ? std::string(reviewed.adapter_profile_) : "unsupported-none-v1",
      .streaming_chat_           = reviewed.streaming_ == reviewed_capability_fact::supported,
      .tool_calls_               = reviewed.tool_calls_ == reviewed_capability_fact::supported,
      .structured_output_        = reviewed.structured_output_ == reviewed_capability_fact::supported,
      .streaming_review_         = capability_review(reviewed.streaming_),
      .tool_calls_review_        = capability_review(reviewed.tool_calls_),
      .structured_output_review_ = capability_review(reviewed.structured_output_),
      .context_limit_       = reviewed.context_limit_ == 0U ? std::nullopt : std::optional<std::size_t>{reviewed.context_limit_},
      .output_limit_        = reviewed.output_limit_ == 0U ? std::nullopt : std::optional<std::size_t>{reviewed.output_limit_},
      .priority_            = reviewed.priority_,
      .status_              = store::model_registry_status::active,
      .chat_support_status_ = supported ? store::model_chat_support::supported : store::model_chat_support::unsupported,
      .interaction_mode_    = image ? store::model_interaction_mode::image : store::model_interaction_mode::text_chat,
      .model_family_        = std::string(reviewed.family_),
      .support_reason_      = std::string(reviewed.reason_),
      .seed_digest_         = {},
      .created_at_          = created_at,
      .retired_at_          = std::nullopt};
  entry.seed_digest_ = crypto::sha256_hex(seed_canonical_bytes(entry));
  return entry;
}

auto parse_inventory(std::string_view json) -> std::expected<std::vector<inventory_identity>, std::string> {
  auto doc_result = etc::json::document::parse(json);
  if (!doc_result)
    return std::unexpected("CLIProxyAPI model discovery returned an invalid catalog");
  auto data_result = doc_result->at_pointer("/data");
  if (!data_result)
    return std::unexpected("CLIProxyAPI model discovery returned an invalid catalog");
  auto arr_result = data_result->get_array();
  if (!arr_result)
    return std::unexpected("CLIProxyAPI model discovery returned an invalid catalog");
  std::vector<inventory_identity> inventory;
  for (const auto item : *arr_result) {
    if (inventory.size() == maximum_catalog_entries)
      return std::unexpected("CLIProxyAPI model discovery exceeded the bounded catalog limit");
    auto id_val = item.at_pointer("/id");
    if (!id_val)
      return std::unexpected("CLIProxyAPI model discovery contained an invalid model identity");
    auto model_sv = id_val->get<std::string_view>();
    if (!model_sv || model_sv->empty() || model_sv->size() > 256U)
      return std::unexpected("CLIProxyAPI model discovery contained an invalid model identity");
    std::string_view       model{*model_sv};
    std::string_view       provider{"cliproxyapi"};
    auto                   owned_by_val = item.at_pointer("/owned_by");
    if (!owned_by_val) {
      if (owned_by_val.error().code() != etc::json::error_code::not_found)
        return std::unexpected("CLIProxyAPI model discovery contained an invalid provider identity");
    } else {
      auto provider_sv = owned_by_val->get<std::string_view>();
      if (!provider_sv)
        return std::unexpected("CLIProxyAPI model discovery contained an invalid provider identity");
      provider = *provider_sv;
    }
    if (provider.empty() || provider.size() > 128U)
      return std::unexpected("CLIProxyAPI model discovery contained an invalid provider identity");
    inventory.push_back({.provider_ = std::string(provider), .model_ = std::string(model)});
  }
  std::ranges::sort(inventory, {}, [](const auto& value) { return std::tie(value.provider_, value.model_); });
  if (std::ranges::adjacent_find(inventory, {}, [](const auto& value) { return std::tie(value.provider_, value.model_); }) !=
      inventory.end())
    return std::unexpected("CLIProxyAPI model discovery contained a duplicate identity");
  return inventory;
}

} // namespace

auto reviewed_model_manifest_generation(std::span<const reviewed_model_manifest_entry> manifest) -> std::string {
  return std::string{"centurion-interactive-chat-sha256-"} + crypto::sha256_hex(manifest_canonical_bytes(manifest));
}

auto interactive_chat_registry_generation() -> std::string {
  static const auto generation = reviewed_model_manifest_generation(reviewed_model_manifest);
  return generation;
}

auto compile_reviewed_model_seed(const reviewed_model_manifest_entry& reviewed, std::string_view generation,
                                 store::timestamp created_at) -> store::model_registry_entry {
  return compile_seed(reviewed, generation, created_at);
}

auto compiled_model_adapter(std::string_view adapter) noexcept -> bool {
  return compiled_adapter_profile_for(adapter).has_value();
}

auto reconcile_interactive_chat_seeds(store::model_registry_repository& repository, store::timestamp created_at)
    -> std::expected<void, store::error> {
  const auto generation = interactive_chat_registry_generation();
  auto       existing   = repository.registry_entries(generation);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  const auto creation_time = [&](std::string_view id) {
    const auto found = std::ranges::find(*existing, id, &store::model_registry_entry::id_);
    return found == existing->end() ? created_at : found->created_at_;
  };
  std::vector<store::model_registry_entry> entries;
  for (const auto& reviewed : reviewed_model_manifest) {
    if (reviewed.classification_ != reviewed_model_classification::supported &&
        reviewed.classification_ != reviewed_model_classification::unsupported)
      continue;
    const auto id = deterministic_registry_entry_id(generation, reviewed);
    entries.push_back(compile_seed(reviewed, generation, creation_time(id)));
  }
  return repository.reconcile(entries);
}

auto qualify_model_catalog(std::string_view catalog_json, std::span<const store::model_registry_entry> registry_entries,
                           const model_qualification_context& context)
    -> std::expected<store::successful_model_refresh, std::string> {
  if (context.snapshot_id_.empty() || context.generation_id_.empty() || context.completed_at_ < context.started_at_)
    return std::unexpected("model qualification context is invalid");
  auto inventory = parse_inventory(catalog_json);
  if (!inventory)
    return std::unexpected(std::move(inventory.error()));

  std::vector<const store::model_registry_entry*>         trusted;
  std::set<std::pair<std::string_view, std::string_view>> trusted_identities;
  for (const auto& entry : registry_entries) {
    if (entry.registry_generation_ != interactive_chat_registry_generation())
      return std::unexpected("trusted model registry generations are mixed");
    if (entry.status_ == store::model_registry_status::retired)
      continue;
    const auto adapter = compiled_adapter_profile_for(entry.endpoint_adapter_);
    const auto fixture = std::ranges::find_if(model_compatibility_fixtures, [&](const auto& candidate) {
      return candidate.provider_ == entry.provider_ && candidate.model_ == entry.model_ &&
             candidate.adapter_profile_ == entry.endpoint_adapter_;
    });
    if (entry.chat_support_status_ == store::model_chat_support::supported &&
        (!adapter || adapter->provider_ != entry.provider_ || !adapter->openai_compatible_transport_ ||
         !adapter->streaming_chat_ || entry.streaming_review_ != store::model_capability_review::supported ||
         entry.tool_calls_review_ != store::model_capability_review::supported ||
         entry.structured_output_review_ != store::model_capability_review::supported ||
         fixture == model_compatibility_fixtures.end()))
      return std::unexpected("trusted model registry references an unsupported compiled adapter");
    if (entry.provider_.empty() || entry.model_.empty() || entry.seed_digest_.size() != 64U)
      return std::unexpected("trusted model registry contains invalid seeded state");
    if (!trusted_identities.emplace(entry.provider_, entry.model_).second)
      return std::unexpected("trusted model registry contains duplicate active identities");
    trusted.push_back(&entry);
  }
  std::ranges::sort(trusted, [](const auto* left, const auto* right) {
    const auto left_preferred  = left->provider_ == preferred_provider && left->model_ == preferred_model;
    const auto right_preferred = right->provider_ == preferred_provider && right->model_ == preferred_model;
    return std::tuple{!left_preferred, left->priority_, left->provider_, left->model_} <
           std::tuple{!right_preferred, right->priority_, right->provider_, right->model_};
  });
  store::successful_model_refresh refresh;
  refresh.entries_.reserve(inventory->size());
  std::vector<std::pair<const store::model_registry_entry*, std::size_t>> matches;
  for (std::size_t index = 0; index < inventory->size(); ++index) {
    const auto& identity = (*inventory)[index];
    const auto  found    = std::ranges::find_if(
        trusted, [&](const auto* entry) { return entry->provider_ == identity.provider_ && entry->model_ == identity.model_; });
    const auto adapter   = found == trusted.end() ? std::optional<compiled_adapter_profile>{}
                                                  : compiled_adapter_profile_for((*found)->endpoint_adapter_);
    const auto qualified = found != trusted.end() && adapter && adapter->provider_ == identity.provider_ &&
                           adapter->openai_compatible_transport_ && adapter->streaming_chat_ && (*found)->streaming_chat_ &&
                           (*found)->chat_support_status_ == store::model_chat_support::supported &&
                           (*found)->interaction_mode_ == store::model_interaction_mode::text_chat &&
                           (*found)->streaming_review_ == store::model_capability_review::supported &&
                           (*found)->tool_calls_review_ == store::model_capability_review::supported &&
                           (*found)->structured_output_review_ == store::model_capability_review::supported;
    refresh.entries_.push_back({.snapshot_id_          = context.snapshot_id_,
                                .ordinal_              = index + 1U,
                                .provider_             = identity.provider_,
                                .model_                = identity.model_,
                                .qualification_status_ = qualified ? store::model_qualification_status::qualified
                                                                   : store::model_qualification_status::unqualified,
                                .qualification_reason_ = found == trusted.end() ? "unknown_model"
                                                         : !qualified           ? "unsupported_profile"
                                                                                : "registry_match"});
    if (qualified)
      matches.emplace_back(*found, index + 1U);
  }
  std::ranges::sort(matches, [&](const auto& left, const auto& right) {
    const auto ordinal = [&](const auto* entry) {
      return static_cast<std::size_t>(std::distance(trusted.begin(), std::ranges::find(trusted, entry)));
    };
    return ordinal(left.first) < ordinal(right.first);
  });

  std::string catalog_canonical;
  for (const auto& identity : *inventory)
    catalog_canonical += canonical_component(identity.provider_) + canonical_component(identity.model_);
  std::string set_canonical;
  for (std::size_t index = 0; index < matches.size(); ++index) {
    const auto& [entry, discovery_ordinal] = matches[index];
    const auto canonical = canonical_component(interactive_chat_qualification_version) +
                           canonical_component(context.snapshot_id_) + canonical_component(entry->id_) +
                           canonical_component(entry->entry_version_) + canonical_component(entry->registry_generation_) +
                           canonical_component(entry->provider_) + canonical_component(entry->model_) +
                           canonical_component(entry->endpoint_adapter_) + std::to_string(discovery_ordinal);
    const auto qualification_hash = crypto::sha256_hex(canonical);
    set_canonical += canonical_component(qualification_hash);
    refresh.routes_.push_back({.generation_id_           = context.generation_id_,
                               .ordinal_                 = index + 1U,
                               .registry_entry_id_       = entry->id_,
                               .discovery_entry_ordinal_ = discovery_ordinal,
                               .provider_                = entry->provider_,
                               .model_                   = entry->model_,
                               .endpoint_adapter_        = entry->endpoint_adapter_,
                               .qualification_hash_      = qualification_hash});
  }
  refresh.snapshot_   = {.id_                = context.snapshot_id_,
                         .source_            = store::model_discovery_source::startup,
                         .principal_         = std::nullopt,
                         .request_id_        = std::nullopt,
                         .status_            = store::model_discovery_status::succeeded,
                         .failure_class_     = std::nullopt,
                         .catalog_digest_    = crypto::sha256_hex(catalog_canonical),
                         .discovered_count_  = refresh.entries_.size(),
                         .qualified_count_   = refresh.routes_.size(),
                         .unqualified_count_ = refresh.entries_.size() - refresh.routes_.size(),
                         .started_at_        = context.started_at_,
                         .completed_at_      = context.completed_at_};
  refresh.generation_ = {.id_                       = context.generation_id_,
                         .snapshot_id_              = context.snapshot_id_,
                         .registry_generation_      = interactive_chat_registry_generation(),
                         .qualification_version_    = std::string(interactive_chat_qualification_version),
                         .qualification_set_digest_ = crypto::sha256_hex(set_canonical),
                         .active_                   = true,
                         .created_at_               = context.completed_at_,
                         .activated_at_             = context.completed_at_};
  return refresh;
}

} // namespace centurion::daemon
