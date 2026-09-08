/**
 * @file
 * @brief Declares run-control behavior injected into the console engine.
 *
 * This factory seam keeps console command routing independent of repository implementation while sharing canonical
 * control transitions, polling, and notification behavior with RunService.
 * @see console_engine.hpp
 * @see run_service.hpp
 */
#pragma once

#include "console_engine.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string_view>

namespace centurion::service {

/** @brief Post-commit workflow event publication adapter. */
using console_event_signal = std::function<void(std::string_view run_id, std::uint64_t sequence)>;

/** @brief Non-blocking live-work stop adapter used after a typed control commit. */
using console_control_signal = std::function<void(std::string_view run_id, bool stop_activities)>;

/**
 * @brief Build the console adapter around the canonical typed RunService boundary.
 * @param database_path Migrated daemon database opened independently per call.
 * @param poll_interval RunService fallback polling interval.
 * @param publish Post-commit event publication adapter.
 * @param signal Non-blocking cooperative stop adapter for live runtime work.
 * @return Executable Protobuf-free operation for console command injection.
 */
auto make_console_run_control_operation(std::filesystem::path database_path, std::chrono::milliseconds poll_interval,
                                        console_event_signal publish, console_control_signal signal)
    -> console_run_control_operation;
/**
 * @brief Build the console adapter from a factory-minted store connection.
 * @param database_factory Checked source for independently opened daemon connections.
 * @param poll_interval RunService fallback polling interval.
 * @param publish Post-commit event publication adapter.
 * @param signal Non-blocking cooperative stop adapter for live runtime work.
 * @return Executable Protobuf-free operation for console command injection.
 */
auto make_console_run_control_operation(database_factory_handle database_factory, std::chrono::milliseconds poll_interval,
                                        console_event_signal publish, console_control_signal signal)
    -> console_run_control_operation;

} // namespace centurion::service
