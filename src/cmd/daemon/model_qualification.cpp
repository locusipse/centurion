module;

#include <simdjson.h>

module centurion.daemon.model_qualification;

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

constexpr auto sha256_constants =
    std::array{0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
               0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
               0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
               0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
               0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
               0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
               0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
               0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

auto sha256(std::string_view input) -> std::string {
  auto       bytes     = std::vector<std::uint8_t>(input.begin(), input.end());
  const auto bit_count = static_cast<std::uint64_t>(bytes.size()) * 8U;
  bytes.push_back(0x80U);
  while (bytes.size() % 64U != 56U)
    bytes.push_back(0U);
  for (int shift = 56; shift >= 0; shift -= 8)
    bytes.push_back(static_cast<std::uint8_t>(bit_count >> shift));
  auto hash = std::array{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  for (std::size_t block = 0; block < bytes.size(); block += 64U) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16U; ++index) {
      const auto offset = block + index * 4U;
      words[index]      = (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
                          (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U) |
                          (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U) | bytes[offset + 3U];
    }
    for (std::size_t index = 16U; index < words.size(); ++index) {
      const auto s0 = std::rotr(words[index - 15U], 7) ^ std::rotr(words[index - 15U], 18) ^ (words[index - 15U] >> 3U);
      const auto s1 = std::rotr(words[index - 2U], 17) ^ std::rotr(words[index - 2U], 19) ^ (words[index - 2U] >> 10U);
      words[index]  = words[index - 16U] + s0 + words[index - 7U] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = hash;
    for (std::size_t index = 0; index < words.size(); ++index) {
      const auto sum1       = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
      const auto choose     = (e & f) ^ (~e & g);
      const auto temporary1 = h + sum1 + choose + sha256_constants[index] + words[index];
      const auto sum0       = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
      const auto majority   = (a & b) ^ (a & c) ^ (b & c);
      const auto temporary2 = sum0 + majority;
      h                     = g;
      g                     = f;
      f                     = e;
      e                     = d + temporary1;
      d                     = c;
      c                     = b;
      b                     = a;
      a                     = temporary1 + temporary2;
    }
    for (std::size_t index = 0; index < hash.size(); ++index)
      hash[index] += std::array{a, b, c, d, e, f, g, h}[index];
  }
  return std::format("{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}", hash[0], hash[1], hash[2], hash[3], hash[4], hash[5],
                     hash[6], hash[7]);
}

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
          .seed_digest_         = sha256(canonical),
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
    const auto qualification_hash = sha256(canonical);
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
                         .catalog_digest_    = sha256(catalog_canonical),
                         .discovered_count_  = refresh.entries_.size(),
                         .qualified_count_   = refresh.routes_.size(),
                         .unqualified_count_ = refresh.entries_.size() - refresh.routes_.size(),
                         .started_at_        = context.started_at_,
                         .completed_at_      = context.completed_at_};
  refresh.generation_ = {.id_                       = context.generation_id_,
                         .snapshot_id_              = context.snapshot_id_,
                         .registry_generation_      = std::string(interactive_chat_registry_generation),
                         .qualification_version_    = std::string(interactive_chat_qualification_version),
                         .qualification_set_digest_ = sha256(set_canonical),
                         .active_                   = true,
                         .created_at_               = context.completed_at_,
                         .activated_at_             = context.completed_at_};
  return refresh;
}

} // namespace centurion::daemon
