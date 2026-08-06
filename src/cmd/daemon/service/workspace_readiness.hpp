/**
 * @file
 * @brief Declares the fail-closed advertisement policy for every workspace capability key.
 *
 * The header carries the workspace half of the daemon's capability surface: the four canonical keys, the three axes
 * (configured, operational, authorized) that decide whether a key is advertised, and the composable probe the transport
 * installs behind `console_service::advertised_capability`.
 * @see console_service.hpp
 * @see artifact_readiness.hpp
 */
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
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

/**
 * @brief Every workspace capability key, in one enumerable list.
 *
 * The health producer iterates this rather than restating the keys, and classifies
 * each one it emits with `is_workspace_tool_capability` below. That is what makes a
 * fifth key inherit its class from the predicate instead of from whichever emission
 * loop its author happened to copy.
 */
inline constexpr std::array<std::string_view, 4> workspace_capability_keys{
    workspace_registry_capability,
    workspace_selection_capability,
    workspace_read_file_tool_capability,
    workspace_read_file_model_capability,
};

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

/**
 * @brief The ingress surface one call arrived over, as advertisement policy sees it.
 *
 * This is deliberately *not* `audit_transport`, whose declaration states it is
 * "never application authority": that enum exists to label a durable audit
 * record and must stay free to gain or merge values for reporting reasons. This
 * one is an authorization input, so it is owned by the policy that reads it and
 * keeps this header free of the audit and Protobuf boundaries.
 *
 * The default is `unspecified` and `unspecified` is never authorized, so a
 * composition root that installs the probe without naming its transport
 * advertises no tool rather than defaulting to the permissive end.
 */
enum class capability_transport : std::uint8_t {
  unspecified, /**< No transport was declared; fail-closed and never authorized. */
  in_process,  /**< The embedded adapter or the gRPC in-process server, inside the daemon's own address space. */
  loopback,    /**< The bearer-token loopback TCP listener (ADR-0003/ADR-0004: 127.0.0.1 or one container namespace). */
  unix_socket, /**< The owner-only Unix domain socket listener. */
  mutual_tls,  /**< The ADR-0032 TLS 1.3 mutual-authentication remote listener. */
};

/**
 * @brief Whether @p transport is a same-host owner surface rather than a remote one.
 *
 * The split mirrors an authority boundary the configuration layer already
 * enforces rather than inventing a second one: `config::unix_service_listener`
 * carries the owner-only `centurion.local.v1` scope by default, and
 * `service_plane` validation *rejects* any certificate principal that is granted
 * that scope. Local surfaces are therefore the daemon owner by construction, and
 * a mutual-TLS principal structurally never is.
 */
[[nodiscard]] auto is_local_capability_transport(capability_transport transport) noexcept -> bool;

/**
 * @brief The authorization axis of workspace advertisement — who is asking, over what.
 *
 * Both members default to their fail-closed values: an unnamed caller on an
 * unnamed transport is authorized for nothing.
 *
 * ## What this can and cannot observe today
 *
 * The loopback listener derives every principal from **one shared bearer token**
 * (`loopback_token_principal`), so every authenticated caller presents the same
 * `principal_` and this axis evaluates identically for all of them. It is
 * therefore a correct and enforced conjunct that **cannot currently be observed
 * to differentiate between callers** — it narrows a mis-composed or remote
 * caller, not one authenticated operator against another. Real per-principal
 * differentiation needs per-principal credentials and is GAP-007 work.
 */
struct workspace_capability_caller {
  std::string          principal_{};                              /**< Opaque authenticated principal; empty is unauthenticated. */
  capability_transport transport_{capability_transport::unspecified}; /**< Ingress surface the call arrived over. */
};

/**
 * @brief Decide the authorization axis for one workspace key.
 *
 * Two conjuncts, each independently fail-closed:
 *
 * 1. **Authenticated** — `principal_` is non-empty. Every transport that serves
 *    the workspace surface authenticates before dispatch, so an empty principal
 *    means the identity was never threaded here and the key must not appear.
 * 2. **Local** — the transport is a same-host owner surface. The model-facing
 *    workspace tool is bounded by ADR-0020's selected-workspace owner grant;
 *    authorization for *remote* principals is open GAP-007 work, so a
 *    mutual-TLS caller is not authorized for the tool keys and they stay absent
 *    for it.
 *
 * The two operator-facing console keys are **not** gated by this axis. They
 * govern whether an operator may register or select a workspace, they have been
 * in the published health contract since the registry landed, and their
 * per-request authorization is the console-lineage check inside
 * `workspace_service`. Withholding them from an authenticated caller would deny
 * `RegisterWorkspace`/`List`/`Show`/`Select` on deployments that have always had
 * them — the same regression that kept `workspace.tools.enabled` off these keys.
 *
 * @param capability Canonical capability key.
 * @param caller Requesting principal and its ingress transport.
 * @return Whether this axis permits @p capability for @p caller; false for unknown keys.
 */
[[nodiscard]] auto authorize_workspace_capability(std::string_view                   capability,
                                                  const workspace_capability_caller& caller) noexcept -> bool;

/** @brief Signature shared with `rpc_capability_probe`, kept Protobuf-free so this header stays includable everywhere. */
using capability_probe = std::function<std::optional<std::uint32_t>(std::string_view)>;

/** @brief Deferred source of the operational axis; invoked at most once per probe. */
using workspace_readiness_source = std::function<workspace_runtime_readiness()>;

/**
 * @brief Decide one workspace key's advertised version from the three axes.
 *
 * The rule is uniform and fail-closed: a key is advertised at version 1 only
 * when it is configured **and** operational **and** authorized for the calling
 * principal on its transport, and is `nullopt` otherwise. There
 * is deliberately no "advertised but degraded" zero for these keys — a zero is
 * not, by itself, a dispatch rejection in `authorize_rpc_capability`, so
 * returning one for an unmet workspace key would open the very gate this task
 * exists to close.
 *
 * The registry and selection keys have no configuration gate and no
 * authorization gate (they are part of the published console contract — see
 * `authorize_workspace_capability`), so for them only their operational evidence
 * decides.
 *
 * Every axis is a conjunct, so adding one can only ever remove a key from the
 * advertised set: for fixed @p configuration and @p readiness no value of
 * @p caller makes `advertise_workspace_capability` return a version where the
 * two-axis decision returned `nullopt`.
 *
 * @param capability Canonical capability key.
 * @param configuration Frozen startup configuration axis.
 * @param readiness Evaluated operational axis.
 * @param caller Requesting principal and transport — the authorization axis.
 * @return `1` when the key is advertised, `nullopt` for an unmet or unknown key.
 */
[[nodiscard]] auto advertise_workspace_capability(std::string_view                          capability,
                                                  const workspace_capability_configuration& configuration,
                                                  const workspace_runtime_readiness&        readiness,
                                                  const workspace_capability_caller& caller) -> std::optional<std::uint32_t>;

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
 * @p caller is taken by value for the same reason: it is a *per-dispatch* fact,
 * unlike the startup-frozen @p configuration, and owning a copy means the probe
 * can never outlive or alias the transport's principal buffer, nor be reused for
 * a second caller.
 *
 * @param configuration Frozen startup configuration axis.
 * @param caller Per-dispatch authorization axis: requesting principal and transport.
 * @param readiness Deferred operational-axis evaluation.
 * @param next Probe consulted for keys this one does not own; empty fails those keys closed.
 * @return A capability probe scoped to the workspace keys.
 */
[[nodiscard]] auto workspace_capability_probe(workspace_capability_configuration configuration,
                                              workspace_capability_caller caller, workspace_readiness_source readiness,
                                              capability_probe next = {}) -> capability_probe;

} // namespace centurion::service
