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

/** @brief Build short-lived-store adapters for console interaction commands. */
auto make_console_interaction_operations(std::filesystem::path database_path,
                                         std::function<void(std::string_view, std::uint64_t)> release_signal = {})
    -> console_interaction_operations;

} // namespace centurion::service
