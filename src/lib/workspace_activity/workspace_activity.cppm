/**
 * @file
 * @brief `filesystem.workspace.read`: read one file of a registered workspace (tech spec D11).
 *
 * A stock activity a workflow schedules by contract. The input names a
 * workspace IDENTITY, never a path: the id is resolved as the principal that
 * admitted the run (the same resolution the provider family and
 * `command.exec@2` use), and the file is read beneath a retained descriptor
 * on that workspace's root with the daemon's handle-relative, no-follow
 * reader, the one the console's `workspace.read_file.v1` tool uses. Absolute
 * paths, dot segments and symlink escapes are refused; the byte ceiling is
 * enforced; content comes back as UTF-8 or, when it is not valid UTF-8,
 * base64, with the marker saying which.
 *
 * Effect `idempotent`: reading changes nothing. Capability
 * `filesystem.workspace.read` (ADR-0020's), so a workflow must also be
 * granted it (ADR-0068).
 */
export module centurion.workspace_activity;

import centurion.activity;
import centurion.async;
import centurion.extension;
import centurion.store;
import std;

export namespace centurion::workspace_activity {

/** @brief The capability the descriptor requires (ADR-0020). */
inline constexpr std::string_view capability = "filesystem.workspace.read";

/** @brief One read, parsed from the activity's input. */
struct read_request {
  std::string                  workspace_id_; /**< Registered workspace identity. */
  std::string                  path_;         /**< Untrusted path relative to the workspace root. */
  std::uint64_t                offset_{};     /**< First byte to read. */
  std::optional<std::uint64_t> length_;       /**< Bytes to read; absent reads to the ceiling. */
};

/**
 * @brief Parse one read from the activity's input JSON.
 * @return The request, or why it was refused. The input is closed:
 *   `workspace`, `path`, and optional `offset` and `length`.
 */
[[nodiscard]] auto parse_request(std::string_view input_json) -> std::expected<read_request, std::string>;

/** @brief The frozen descriptor: `filesystem.workspace.read@1`, idempotent, requiring the capability. */
[[nodiscard]] auto descriptor() -> extension::activity_descriptor;

/** @brief What every attempt needs beyond its own input. */
struct handler_settings {
  store::options                    database_; /**< Opened per attempt to resolve the workspace. */
  store::workspace_read_tool_limits limits_{}; /**< Path, byte and result ceilings. */
};

/** @brief The per-attempt handler factory for the descriptor. */
[[nodiscard]] auto extension_factory(handler_settings settings) -> extension::activity_factory;

/**
 * @brief The capability `workspace.register` and `workspace.unregister` require (decision 1156).
 *
 * The power to create or disable a workspace root for the run's owning
 * principal, separate from `filesystem.workspace.write`: registering a root
 * is not writing a file.
 */
inline constexpr std::string_view register_capability = "filesystem.workspace.register";

/**
 * @brief `workspace.register@1`: register a host-native directory as a workspace of the run's owner (task 6704).
 *
 * Input `{"root", "display_name"?, "read_only"?}`; result
 * `{"workspace", "revision", "replayed"}`. It wraps the RegisterWorkspace
 * path itself, so canonicalisation, the host/daemon path agreement and
 * idempotency by canonical root are the RPC's own. The activity's id is the
 * request id, so a retried attempt replays rather than registering twice.
 * Effect `idempotent`.
 */
[[nodiscard]] auto register_descriptor() -> extension::activity_descriptor;

/**
 * @brief `workspace.unregister@1`: disable one of the run owner's workspaces at its current revision.
 *
 * Input `{"workspace"}`; result `{"workspace", "revision", "replayed"}`.
 * Another principal's workspace reads as missing. Effect `idempotent`.
 */
[[nodiscard]] auto unregister_descriptor() -> extension::activity_descriptor;

/** @brief What the registration activities need beyond their input. */
struct registry_settings {
  store::options database_; /**< Opened per attempt. */
};

/** @brief The per-attempt handler factory for `workspace.register@1`. */
[[nodiscard]] auto register_factory(registry_settings settings) -> extension::activity_factory;

/** @brief The per-attempt handler factory for `workspace.unregister@1`. */
[[nodiscard]] auto unregister_factory(registry_settings settings) -> extension::activity_factory;

} // namespace centurion::workspace_activity
