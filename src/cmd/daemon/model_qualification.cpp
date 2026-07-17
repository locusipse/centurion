module;

#include <simdjson.h>

module centurion.daemon.model_qualification;

import centurion.crypto;
import std;

namespace centurion::daemon {
namespace {

constexpr auto maximum_catalog_entries = std::size_t{4096};
constexpr auto preferred_provider      = std::string_view{"openai"};
constexpr auto preferred_model         = std::string_view{"gpt-5.4-mini"};
constexpr auto endpoint_adapter        = std::string_view{"openai-chat-completions-v1"};

struct inventory_identity {
  std::string provider_;
  std::string model_;
};

auto canonical_component(std::string_view value) -> std::string {
  return std::format("{}:{}", value.size(), value);
}

auto seed(std::string id, std::string model, std::size_t priority, store::timestamp created_at) -> store::model_registry_entry {
  const auto canonical = canonical_component(interactive_chat_registry_generation) + canonical_component("1") +
                         canonical_component(preferred_provider) + canonical_component(model) +
                         canonical_component(endpoint_adapter) + canonical_component("1") + canonical_component("1") +
                         canonical_component("0") + canonical_component("128000") + canonical_component("16384") +
                         canonical_component(std::to_string(priority));
  return {.id_                  = std::move(id),
          .provider_            = std::string(preferred_provider),
          .model_               = std::move(model),
          .registry_generation_ = std::string(interactive_chat_registry_generation),
          .entry_version_       = "1",
          .endpoint_adapter_    = std::string(endpoint_adapter),
          .streaming_chat_      = true,
          .tool_calls_          = true,
          .structured_output_   = false,
          .context_limit_       = 128'000U,
          .output_limit_        = 16'384U,
          .priority_            = priority,
          .status_              = store::model_registry_status::active,
          .seed_digest_         = crypto::sha256_hex(canonical),
          .created_at_          = created_at,
          .retired_at_          = std::nullopt};
}

auto parse_inventory(std::string_view json) -> std::expected<std::vector<inventory_identity>, std::string> {
  simdjson::dom::parser  parser;
  simdjson::dom::element document;
  simdjson::dom::element data;
  if (parser.parse(json).get(document) || !document.is_object() || document["data"].get(data) || !data.is_array())
    return std::unexpected("CLIProxyAPI model discovery returned an invalid catalog");
  std::vector<inventory_identity> inventory;
  for (const auto item : simdjson::dom::array(data)) {
    if (inventory.size() == maximum_catalog_entries)
      return std::unexpected("CLIProxyAPI model discovery exceeded the bounded catalog limit");
    std::string_view model;
    if (!item.is_object() || item["id"].get(model) || model.empty() || model.size() > 256U)
      return std::unexpected("CLIProxyAPI model discovery contained an invalid model identity");
    std::string_view provider{"cliproxyapi"};
    const auto       provider_status = item["owned_by"].get(provider);
    if (provider_status != simdjson::SUCCESS && provider_status != simdjson::NO_SUCH_FIELD)
      return std::unexpected("CLIProxyAPI model discovery contained an invalid provider identity");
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

auto compiled_model_adapter(std::string_view adapter) noexcept -> bool {
  return adapter == endpoint_adapter;
}

auto reconcile_interactive_chat_seeds(store::model_registry_repository& repository, store::timestamp created_at)
    -> std::expected<void, store::error> {
  auto existing = repository.registry_entries(interactive_chat_registry_generation);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  const auto creation_time = [&](std::string_view id) {
    const auto found = std::ranges::find(*existing, id, &store::model_registry_entry::id_);
    return found == existing->end() ? created_at : found->created_at_;
  };
  auto entries = std::array{
      seed("019d0000-0000-7000-8000-000000000901", "gpt-5.4-mini", 10U, creation_time("019d0000-0000-7000-8000-000000000901")),
      seed("019d0000-0000-7000-8000-000000000902", "gpt-5.4", 20U, creation_time("019d0000-0000-7000-8000-000000000902")),
  };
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
    if (entry.registry_generation_ != interactive_chat_registry_generation)
      return std::unexpected("trusted model registry generations are mixed");
    if (entry.status_ == store::model_registry_status::retired)
      continue;
    if (!compiled_model_adapter(entry.endpoint_adapter_))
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
    const auto qualified = found != trusted.end() && (*found)->streaming_chat_;
    refresh.entries_.push_back({.snapshot_id_          = context.snapshot_id_,
                                .ordinal_              = index + 1U,
                                .provider_             = identity.provider_,
                                .model_                = identity.model_,
                                .qualification_status_ = qualified ? store::model_qualification_status::qualified
                                                                   : store::model_qualification_status::unqualified,
                                .qualification_reason_ = found == trusted.end()       ? "unknown_model"
                                                         : !(*found)->streaming_chat_ ? "unsupported_profile"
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
                         .registry_generation_      = std::string(interactive_chat_registry_generation),
                         .qualification_version_    = std::string(interactive_chat_qualification_version),
                         .qualification_set_digest_ = crypto::sha256_hex(set_canonical),
                         .active_                   = true,
                         .created_at_               = context.completed_at_,
                         .activated_at_             = context.completed_at_};
  return refresh;
}

} // namespace centurion::daemon
