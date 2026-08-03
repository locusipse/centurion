/**
 * @file
 * @brief Defines the sandboxed Lua evaluator factory and compatibility surface.
 *
 * Daemon composition uses this module to create resource-bounded evaluators for versioned workflow definitions; the
 * resulting evaluator speaks only the durable command protocol owned by `centurion.workflow`.
 * @see centurion.workflow
 * @see centurion.store
 */
export module centurion.lua;

import centurion.workflow;
import std;

namespace centurion::lua {

/** @brief Resource ceilings applied independently to every fresh Lua evaluation. */
export struct sandbox_limits {
  std::size_t   memory_bytes_{4U * 1024U * 1024U}; /**< Maximum Lua allocator ownership. */
  std::uint64_t instructions_{1'000'000};          /**< Approximate VM instruction ceiling. */
};

/** @brief Frozen host-function surface selected by a workflow engine version. */
export enum class host_api {
  completion_v0, /**< Completion-only compatibility surface for `lua-5.5`. */
  durable_v1,    /**< Input and durable activity surface for `lua-5.5-v1`. */
  durable_v2,    /**< V1 plus durable operator interactions for `lua-5.5-v2`. */
};

/**
 * @brief Return the frozen Lua language compatibility line.
 * @return `"5.5"` for definitions accepted by this adapter.
 */
export auto language_version() noexcept -> std::string_view;

/**
 * @brief Return the immutable engine version associated with a host surface.
 * @param api Host-function compatibility surface.
 * @return Exact engine-version registry key.
 */
export auto engine_version(host_api api) noexcept -> std::string_view;

/**
 * @brief Create a fresh-state, source-only Lua workflow evaluator.
 * @param limits Per-evaluation memory and instruction ceilings.
 * @return Evaluator compatible with `engine_version = "lua-5.5"`, or a configuration diagnostic.
 * @note The initial host surface contains only `workflow.complete(result_json)` and opens no standard libraries.
 */
export auto make_evaluator(sandbox_limits limits = {}) -> std::expected<workflow::evaluator, std::string>;

/**
 * @brief Create a fresh-state, source-only Lua workflow evaluator for a frozen host surface.
 * @param api Host-function compatibility surface.
 * @param limits Per-evaluation memory and instruction ceilings.
 * @return Evaluator compatible with `engine_version(api)`, or a configuration diagnostic.
 */
export auto make_evaluator(host_api api, sandbox_limits limits = {}) -> std::expected<workflow::evaluator, std::string>;

} // namespace centurion::lua
