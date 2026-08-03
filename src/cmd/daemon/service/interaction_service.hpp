/**
 * @file
 * @brief Declares the canonical interaction application service.
 *
 * Console and transport adapters invoke this private Protobuf-facing boundary, which coordinates authorization with
 * the interaction and console repositories.
 * @see interaction_service.cpp
 * @see interaction_console_bridge.hpp
 */
#pragma once

#include "run_service.hpp"

#include <centurion/v1/interaction.pb.h>
#include <expected>
#include <functional>
#include <string_view>

namespace centurion::store {
class console_repository;
class interaction_repository;
} // namespace centurion::store

namespace centurion::service {

/** @brief Protobuf request selecting an authorized interaction page. */
using list_interactions_request = ::centurion::v1::ListInteractionsRequest;

/** @brief Protobuf response containing an authorized interaction page. */
using list_interactions_response = ::centurion::v1::ListInteractionsResponse;

/** @brief Protobuf request idempotently answering one interaction. */
using answer_interaction_request = ::centurion::v1::AnswerInteractionRequest;

/** @brief Protobuf response containing one durable answer result. */
using answer_interaction_response = ::centurion::v1::AnswerInteractionResponse;

/** @brief Non-blocking post-commit hint for a newly released workflow run. */
using interaction_release_signal = std::function<void(std::string_view run_id, std::uint64_t event_sequence)>;

/** @brief Daemon application service for selected-console durable interactions. */
class interaction_service {
  store::interaction_repository* _repository;
  store::console_repository*     _consoles;
  clock_source                   _clock;
  interaction_release_signal     _release_signal;

public:
  /**
   * @brief Attach interaction operations to their durable repository.
   * @param repository Repository that must outlive this service.
   * @param consoles Selected-console authorization repository that must outlive this service.
   * @param clock Timestamp source; an empty source uses the system clock.
   * @param release_signal Optional post-commit workflow-supervisor wake hint.
   */
  explicit interaction_service(store::interaction_repository& repository, store::console_repository& consoles,
                               clock_source clock = {}, interaction_release_signal release_signal = {});

  /**
   * @brief Read one bounded stable page through selected-console lineage.
   * @param request Console, status, page size, and opaque continuation token.
   * @param principal Authenticated caller principal.
   * @return Authorized safe projections or a classified failure.
   */
  [[nodiscard]] auto list(const list_interactions_request& request, std::string_view principal) const
      -> std::expected<list_interactions_response, error>;

  /**
   * @brief Commit or replay one validated answer and eligible run release.
   * @param request Idempotency, console, interaction, answer, and optional cursor.
   * @param principal Authenticated caller principal.
   * @return Original, replayed, or achieved-state answer result.
   */
  auto answer(const answer_interaction_request& request, std::string_view principal)
      -> std::expected<answer_interaction_response, error>;
};

} // namespace centurion::service
