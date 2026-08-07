/**
 * @file
 * @brief Defines the public entry point and options for the terminal TUI.
 *
 * Top-level CLI dispatch invokes this module; its implementation composes all private TUI components with the console
 * transport boundary.
 * @see centurion.cli
 * @see centurion.cli.console_controller
 */
module;

#include "ingress.hpp"

export module centurion.cli.tui_runtime;

import std;

namespace centurion::cli {

/** @brief Startup selection for the daemon-backed full-screen console. */
export struct tui_runtime_options {
  std::optional<std::filesystem::path> config_directory_; /**< Optional endpoint/auth discovery override. */
  std::optional<std::string>           session_id_;       /**< Existing durable console session to resume. */
};

/**
 * @brief Run the full-screen TUI while a CLI-private controller follows daemon events.
 * @param options Endpoint and optional durable-session selection.
 * @return Success after local exit, or a classified daemon/transport startup failure.
 */
export auto run_terminal_tui(const tui_runtime_options& options = {}) -> std::expected<void, ingress_error>;

} // namespace centurion::cli
