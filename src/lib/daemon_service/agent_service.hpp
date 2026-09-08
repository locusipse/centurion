/**
 * @file
 * @brief Declares the daemon-private generalized-agent service adapter.
 *
 * This exceptional header connects generated agent messages to store repositories and the shared run-authorization
 * boundary used by transport adapters.
 * @see agent_service.cpp
 * @see rpc_dispatch.hpp
 */
#pragma once

#include "run_service.hpp"

#include <centurion/v1/agent.pb.h>
#include <expected>
#include <string_view>

namespace centurion::store {
class agent_turn_repository;
class tool_call_repository;
class workflow_repository;
} // namespace centurion::store

namespace centurion::service {

/** @brief Owner-authorized bounded projection of durable generalized turns. */
class agent_service {
  store::agent_turn_repository* _turns;
  store::tool_call_repository*  _tools;
  store::workflow_repository*   _runs;

public:
  /**
   * @brief Attach the inspection adapter to durable repositories.
   * @param turns Generalized-turn authority.
   * @param tools Logical tool-call authority.
   * @param runs Owning workflow-run authority.
   */
  agent_service(store::agent_turn_repository& turns, store::tool_call_repository& tools,
                store::workflow_repository& runs) noexcept;

  /**
   * @brief Return one bounded, redacted, owner-authorized turn aggregate.
   * @param request Exact console, turn, and optional allowlisted view.
   * @param principal Authenticated principal.
   * @return Safe aggregate or a classified non-leaking failure.
   */
  [[nodiscard]] auto get(const ::centurion::v1::GetAgentTurnRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::GetAgentTurnResponse, error>;
};

} // namespace centurion::service
