/**
 * @file
 * @brief Declares the daemon-private embedded run ingress seam.
 *
 * Engine and tests use this exceptional header to admit runs without transport framing while still traversing the
 * canonical service and persistence rules.
 * @see run_service.hpp
 * @see embedded_reference.hpp
 */
#pragma once

#include "database_factory_handle.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>

// This header is deliberately free of Protocol Buffer and `centurion.store`
// types so it can be included from the `centurion.daemon` module unit without
// dragging generated headers or a module-attached forward declaration into a
// named-module translation unit. The implementation (ingress.cpp) is a plain
// (non-module) translation unit that owns the Protobuf and store boundary, the
// same pattern used by `centurion::service`.

namespace centurion::daemon {

/**
 * @brief Parameters for starting a workflow run through the embedded service.
 *
 * The run is created against an already-migrated database by minting a
 * short-lived repository connection from the injected factory.
 */
struct start_run_input {
  service::database_factory_handle database_factory;  /**< Checked source for the migrated SQLite connection. */
  std::string                      request_id;        /**< Principal-scoped UUIDv7 idempotency key. */
  std::string                      definition_id;     /**< Identifier of an existing workflow definition. */
  std::string                      input_json{"{}"};  /**< Canonical JSON object supplied as workflow input. */
  std::string                      policy_snapshot{}; /**< Resolved canonical policy frozen for this admission. */
  std::string                      budget_snapshot{}; /**< Resolved canonical budget frozen for this admission. */
  bool                             auto_resume{true}; /**< Whether startup recovery may resume the run. */
};

/** @brief Durable outcome of an embedded start request. */
struct start_run_outcome {
  std::string   run_id;              /**< Identifier of the created or recovered run. */
  std::string   status;              /**< Human-readable run status name. */
  std::uint64_t last_event_sequence; /**< Committed event sequence after the start. */
};

/**
 * @brief Start a workflow run through the embedded Protobuf application service.
 * @param input Factory, idempotency key, definition, and workflow input.
 * @return Durable start outcome, or a human-readable failure message.
 */
auto start_run_embedded(const start_run_input& input) -> std::expected<start_run_outcome, std::string>;

} // namespace centurion::daemon
