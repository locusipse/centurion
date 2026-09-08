/**
 * @file
 * @brief Implements serialized discovery, qualification, and model-registry refresh.
 *
 * Refresh operations obtain provider inventory through chat prerequisites, qualify the complete snapshot, and commit
 * an atomic generation while retaining bounded health and failure evidence.
 * @see centurion.daemon.model:refresh
 * @see chat_prerequisites.hpp
 */
module;

#include "chat_prerequisites.hpp"

module centurion.daemon.model;

import :qualification;
import std;

namespace centurion::daemon {
namespace {

auto bounded(std::string value) -> std::string {
  constexpr auto maximum = std::size_t{256};
  if (value.size() > maximum)
    value.resize(maximum);
  return value;
}

auto result_from(const store::model_discovery_snapshot& snapshot, std::optional<std::string> generation_id,
                 const store::model_catalog_revision& revision, bool replayed) -> model_refresh_result {
  return {.snapshot_id_             = snapshot.id_,
          .generation_id_           = std::move(generation_id),
          .status_                  = snapshot.status_,
          .failure_class_           = snapshot.failure_class_,
          .discovered_count_        = snapshot.discovered_count_,
          .qualified_count_         = snapshot.qualified_count_,
          .unqualified_count_       = snapshot.unqualified_count_,
          .completed_at_            = *snapshot.completed_at_,
          .replayed_                = replayed,
          .catalog_revision_        = revision.sequence_,
          .catalog_revision_source_ = revision.source_,
          .availability_stale_      = revision.source_ == store::model_catalog_revision_source::refresh_failed,
          .readiness_state_         = revision.readiness_state_,
          .readiness_reason_        = revision.reason_};
}

auto committed_result(store::model_registry_repository& repository, const store::model_discovery_snapshot& snapshot,
                      std::optional<std::string> generation_id, bool replayed)
    -> std::expected<model_refresh_result, std::string> {
  auto revision = repository.catalog_revision_for_snapshot(snapshot.id_);
  if (!revision)
    return std::unexpected(std::string(revision.error().message()));
  if (!*revision)
    return std::unexpected("committed model refresh has no catalog revision");
  return result_from(snapshot, std::move(generation_id), **revision, replayed);
}

auto ledger_identity(const model_refresh_request& request) -> std::optional<store::rpc_request_identity> {
  if (request.source_ != store::model_discovery_source::manual)
    return std::nullopt;
  if (!request.principal_ || !request.request_id_ || !request.request_sha256_)
    return std::nullopt;
  return store::rpc_request_identity{.principal_      = *request.principal_,
                                     .request_id_     = *request.request_id_,
                                     .api_version_    = "centurion.v1",
                                     .service_        = "centurion.daemon.ModelRegistry",
                                     .method_         = "Refresh",
                                     .request_sha256_ = *request.request_sha256_};
}

} // namespace

model_refresh_service::model_refresh_service(store::model_registry_repository& repository,
                                             service::chat_prerequisite_gate&  chat_prerequisites,
                                             std::function<std::string()> identifiers, std::function<store::timestamp()> clock)
    : _repository(&repository), _chat_prerequisites(&chat_prerequisites), _identifiers(std::move(identifiers)),
      _clock(std::move(clock)) {
}

auto model_refresh_service::refresh(const model_refresh_request& request, model_discovery_operation discover)
    -> std::expected<model_refresh_result, std::string> {
  std::scoped_lock lock(_mutex);
  const auto       ledger = ledger_identity(request);
  if (!discover || !_identifiers || !_clock || (request.source_ == store::model_discovery_source::manual && !ledger) ||
      (request.source_ == store::model_discovery_source::startup &&
       (request.principal_ || request.request_id_ || request.request_sha256_)))
    return std::unexpected("model refresh request is invalid");

  if (ledger) {
    auto replayed = _repository->replay_refresh(*ledger);
    if (!replayed)
      return std::unexpected(std::string(replayed.error().message()));
    if (*replayed) {
      auto generation = _repository->generation_for_snapshot((**replayed).id_);
      if (!generation)
        return std::unexpected(std::string(generation.error().message()));
      return committed_result(*_repository, **replayed, *generation ? std::optional((*generation)->id_) : std::nullopt, true);
    }
  }

  const auto started_at  = _clock();
  const auto snapshot_id = _identifiers();
  const auto fail = [&](std::string failure_class, std::string detail) -> std::expected<model_refresh_result, std::string> {
    const auto                                                   completed_at = _clock();
    store::model_discovery_snapshot                              snapshot{.id_            = snapshot_id,
                                                                          .source_        = request.source_,
                                                                          .principal_     = request.principal_,
                                                                          .request_id_    = request.request_id_,
                                                                          .status_        = store::model_discovery_status::failed,
                                                                          .failure_class_ = std::move(failure_class),
                                                                          .catalog_digest_    = std::nullopt,
                                                                          .discovered_count_  = 0U,
                                                                          .qualified_count_   = 0U,
                                                                          .unqualified_count_ = 0U,
                                                                          .started_at_        = started_at,
                                                                          .completed_at_      = completed_at};
    std::expected<store::model_discovery_snapshot, store::error> recorded = snapshot;
    if (ledger) {
      recorded = _repository->record_failed_refresh(snapshot, *ledger);
    } else if (auto stored = _repository->record_failed_refresh(snapshot); !stored) {
      recorded = std::unexpected(std::move(stored.error()));
    }
    _chat_prerequisites->clear_runtime_evidence();
    _health = {.ready_ = false, .detail_ = bounded(std::move(detail))};
    if (!recorded)
      return std::unexpected(std::string(recorded.error().message()));
    return committed_result(*_repository, *recorded, std::nullopt, false);
  };

  std::expected<std::string, model_discovery_failure> catalog;
  try {
    catalog = discover();
  } catch (const std::exception&) {
    return fail("transport_failure", "model discovery transport threw an exception");
  } catch (...) {
    return fail("transport_failure", "model discovery transport threw a non-standard exception");
  }
  if (!catalog)
    return fail(catalog.error().failure_class_, catalog.error().detail_);

  auto registry = _repository->registry_entries(interactive_chat_registry_generation());
  if (!registry)
    return fail("registry_unavailable", "trusted model registry is unavailable");
  const auto completed_at = _clock();
  auto       refresh      = qualify_model_catalog(
      *catalog, *registry,
      {.snapshot_id_ = snapshot_id, .generation_id_ = _identifiers(), .started_at_ = started_at, .completed_at_ = completed_at});
  if (!refresh)
    return fail("invalid_catalog", refresh.error());
  refresh->snapshot_.source_     = request.source_;
  refresh->snapshot_.principal_  = request.principal_;
  refresh->snapshot_.request_id_ = request.request_id_;

  std::expected<store::model_discovery_snapshot, store::error> activated = refresh->snapshot_;
  if (ledger) {
    activated = _repository->activate_refresh(*refresh, *ledger);
  } else if (auto stored = _repository->activate_refresh(*refresh); !stored) {
    activated = std::unexpected(std::move(stored.error()));
  }
  if (!activated)
    return fail("persistence_failure", "qualified model catalog could not be persisted");

  service::chat_runtime_evidence evidence{.profile_ = "interactive.chat.default", .routes_ = {}, .maximum_tool_calls_ = 8U};
  for (const auto& route : refresh->routes_) {
    const auto entry = std::ranges::find(*registry, route.registry_entry_id_, &store::model_registry_entry::id_);
    if (entry == registry->end())
      return fail("invalid_registry", "qualified route lost its trusted registry provenance");
    evidence.routes_.push_back({.qualified_generation_id_      = refresh->generation_.id_,
                                .qualified_route_ordinal_      = route.ordinal_,
                                .registry_entry_id_            = route.registry_entry_id_,
                                .provider_                     = route.provider_,
                                .model_                        = route.model_,
                                .endpoint_adapter_             = route.endpoint_adapter_,
                                .registry_entry_version_       = entry->entry_version_,
                                .registry_generation_          = refresh->generation_.registry_generation_,
                                .discovery_snapshot_id_        = refresh->snapshot_.id_,
                                .qualification_version_        = refresh->generation_.qualification_version_,
                                .qualification_hash_           = route.qualification_hash_,
                                .qualification_set_digest_     = refresh->generation_.qualification_set_digest_,
                                .turn_routing_snapshot_id_     = std::nullopt,
                                .turn_route_candidate_ordinal_ = std::nullopt});
  }
  if (evidence.routes_.empty()) {
    _chat_prerequisites->clear_runtime_evidence();
    _health = {.ready_ = false, .detail_ = "model discovery returned no exact trusted registry match"};
  } else if (auto published = _chat_prerequisites->install_runtime_evidence(std::move(evidence)); !published) {
    return fail("publication_failure", published.error());
  } else {
    _health = {.ready_ = true, .detail_ = "qualified bounded streaming chat routes are executable"};
  }
  return committed_result(*_repository, *activated, refresh->generation_.id_, false);
}

auto model_refresh_service::health() const -> model_refresh_health {
  std::scoped_lock lock(_mutex);
  return _health;
}

} // namespace centurion::daemon
