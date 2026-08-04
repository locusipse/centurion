/**
 * @file
 * @brief Declares the fail-closed advertisement policy for every workspace capability key.
 *
 * The header carries the workspace half of the daemon's capability surface: the four canonical keys, the two axes
 * (configured, operational) that decide whether a key is advertised, and the composable probe the transport installs
 * behind `console_service::advertised_capability`.
 * @see console_service.hpp
 * @see artifact_readiness.hpp
 */
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace centurion::store {
class tool_registry_repository;
class workspace_repository;
} // namespace centurion::store

namespace centurion::service {

/**
 * @brief The two console-plane workspace capability keys.
 *
 * These cover the operator-facing registry (register/unregister/list/show) and
 * explicit console selection. They are a different executable layer from the
 * model-facing tool below and are deliberately **not** gated on the
 * `workspace.tools.*` opt-in: that opt-in governs what a model may call, not
 * whether an operator may register a workspace.
 */
inline constexpr std::string_view workspace_registry_capability  = "centurion.workspace.registry";
inline constexpr std::string_view workspace_selection_capability = "centurion.workspace.selection";

/**
 * @brief The per-tool key naming the versioned workspace read tool itself.
 *
 * Version 1 means the complete daemon-wide runtime slice is executable: the
 * compiled definition is reconciled into the registry at its exact frozen digest
 * and the registry/selection layers beneath it are queryable.
 */
inline constexpr std::string_view workspace_read_file_tool_capability = "workspace.read_file.v1";

/**
 * @brief The per-capability key naming the model authority that tool carries.
 *
 * `filesystem.workspace.read` is the only model capability associated with
 * `workspace.read_file.v1`, so the two keys are advertised from identical
 * evidence. They are both published because they answer different client
 * questions: a client negotiating a *tool* asks for the versioned tool name it
 * will see in a provider tool list, while a client (or grant) reasoning about
 * *authority* asks for the capability that appears in `workspace_grants`.
 */
inline constexpr std::string_view workspace_read_file_model_capability = "filesystem.workspace.read";

/** @brief Whether @p capability is one of the four workspace capability keys. */
[[nodiscard]] auto is_workspace_capability(std::string_view capability) noexcept -> bool;

/** @brief Whether @p capability is one of the two model-facing workspace tool keys. */
[[nodiscard]] auto is_workspace_tool_capability(std::string_view capability) noexcept -> bool;

/**
 * @brief The configuration axis of workspace advertisement, frozen at daemon startup.
 *
 * Defaults are the fail-closed values, so a composition root that forgets to
 * supply the resolved configuration advertises no tool, never a tool it has not
 * been told to offer.
 */
struct workspace_capability_configuration {
  bool tools_enabled_{false}; /**< Resolved `workspace.tools.enabled`; the opt-in for the model-facing tool surface. */
};

/**
 * @brief The operational axis of workspace advertisement, evaluated against the live store.
 *
 * Each flag answers "is this layer's runtime slice executable right now?" and
 * every flag defaults to false so an unevaluated readiness advertises nothing.
 */
struct workspace_runtime_readiness {
  bool registry_ready_{false};  /**< The workspace registry schema is queryable. */
  bool selection_ready_{false}; /**< The console workspace-selection schema is queryable. */
  bool read_tool_ready_{false}; /**< The compiled read-tool definition is reconciled at its exact frozen digest. */
};

/** @brief Signature shared with `rpc_capability_probe`, kept Protobuf-free so this header stays includable everywhere. */
using capability_probe = std::function<std::optional<std::uint32_t>(std::string_view)>;

/** @brief Deferred source of the operational axis; invoked at most once per probe. */
using workspace_readiness_source = std::function<workspace_runtime_readiness()>;

/**
 * @brief Decide one workspace key's advertised version from the two axes.
 *
 * The rule is uniform and fail-closed: a key is advertised at version 1 only
 * when it is configured **and** operational, and is `nullopt` otherwise. There
 * is deliberately no "advertised but degraded" zero for these keys — a zero is
 * not, by itself, a dispatch rejection in `authorize_rpc_capability`, so
 * returning one for an unmet workspace key would open the very gate this task
 * exists to close.
 *
 * The registry and selection keys have no configuration gate (they are part of
 * the published console contract), so for them "configured" is always true and
 * only their operational evidence decides.
 *
 * @param capability Canonical capability key.
 * @param configuration Frozen startup configuration axis.
 * @param readiness Evaluated operational axis.
 * @return `1` when the key is advertised, `nullopt` for an unmet or unknown key.
 */
[[nodiscard]] auto advertise_workspace_capability(std::string_view                          capability,
                                                  const workspace_capability_configuration& configuration,
                                                  const workspace_runtime_readiness& readiness) -> std::optional<std::uint32_t>;

/**
 * @brief Evaluate the operational axis against one already-open store connection.
 *
 * Both repositories must be attached to the connection the caller already
 * opened for this dispatch, so evaluation adds no connection and no transaction.
 * The registry and selection layers are probed independently with `LIMIT 0`
 * schema projections, and the tool layer is one primary-key read of the compiled
 * definition compared against its frozen digest — no filesystem access, no
 * workspace traversal, and nothing that depends on which principal is asking.
 *
 * @param workspaces Workspace registry repository on the caller's connection.
 * @param tools Compiled tool-registry repository on the caller's connection.
 * @return The three operational flags; any probe failure leaves its flag false.
 */
[[nodiscard]] auto evaluate_workspace_runtime_readiness(const store::workspace_repository&     workspaces,
                                                        const store::tool_registry_repository& tools)
    -> workspace_runtime_readiness;

/**
 * @brief Build the composable fail-closed probe for the workspace keys.
 *
 * The returned probe answers only workspace keys and delegates everything else
 * to @p next (chaining, for example, to the artifact probe), returning `nullopt`
 * when no link in the chain owns the key. @p readiness is invoked lazily and at
 * most once per probe instance, so a health call that asks for all four keys
 * pays for one evaluation and a gated call that asks for none pays for zero.
 *
 * Probes are built per dispatch over that dispatch's own connection, so the
 * memoization is confined to a single call and can never serve a stale answer
 * to a later one.
 *
 * @param configuration Frozen startup configuration axis.
 * @param readiness Deferred operational-axis evaluation.
 * @param next Probe consulted for keys this one does not own; empty fails those keys closed.
 * @return A capability probe scoped to the workspace keys.
 */
[[nodiscard]] auto workspace_capability_probe(workspace_capability_configuration configuration,
                                              workspace_readiness_source readiness, capability_probe next = {})
    -> capability_probe;

} // namespace centurion::service
