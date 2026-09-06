/**
 * @file
 * @brief Declares interaction operations injected into the console engine.
 *
 * This private factory boundary prevents the console layer from opening repositories directly and allows engine
 * composition to supply durable interaction behavior and release notifications.
 * @see console_engine.hpp
 * @see interaction_service.hpp
 */
#pragma once

#include "console_engine.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string_view>

namespace centurion::service {

/** @brief Pair of console adapters backed exclusively by the typed InteractionService. */
struct console_interaction_operations {
  console_interaction_list_operation   list_;
  console_interaction_answer_operation answer_;
};

/**
 * @brief Build short-lived-store adapters for console interaction commands.
 * @param database_path Migrated daemon database opened independently per call.
 * @param release_signal Optional post-commit event publication adapter.
 * @return Protobuf-free operations for listing and answering console interactions.
 */
auto make_console_interaction_operations(std::filesystem::path                                database_path,
                                         std::function<void(std::string_view, std::uint64_t)> release_signal = {})
    -> console_interaction_operations;
/**
 * @brief Build factory-minted adapters for console interaction commands.
 * @param database_factory Checked source for independently opened daemon connections.
 * @param release_signal Optional post-commit event publication adapter.
 * @return Protobuf-free operations for listing and answering console interactions.
 */
auto make_console_interaction_operations(database_factory_handle                              database_factory,
                                         std::function<void(std::string_view, std::uint64_t)> release_signal = {})
    -> console_interaction_operations;

} // namespace centurion::service
