export module centurion.lua;

import centurion.workflow;
import std;

namespace centurion::lua {

/** @brief Resource ceilings applied independently to every fresh Lua evaluation. */
export struct sandbox_limits {
  std::size_t   memory_bytes_{4U * 1024U * 1024U}; /**< Maximum Lua allocator ownership. */
  std::uint64_t instructions_{1'000'000};          /**< Approximate VM instruction ceiling. */
};

/**
 * @brief Return the frozen Lua language compatibility line.
 * @return `"5.5"` for definitions accepted by this adapter.
 */
export auto language_version() noexcept -> std::string_view;

/**
 * @brief Create a fresh-state, source-only Lua workflow evaluator.
 * @param limits Per-evaluation memory and instruction ceilings.
 * @return Evaluator compatible with `engine_version = "lua-5.5"`, or a configuration diagnostic.
 * @note The initial host surface contains only `workflow.complete(result_json)` and opens no standard libraries.
 */
export auto make_evaluator(sandbox_limits limits = {}) -> std::expected<workflow::evaluator, std::string>;

} // namespace centurion::lua
