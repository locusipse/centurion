/// @file
/// @brief Centurion's composition of centurion-engine: the registry of Centurion's activities, and the runtime
/// options a Centurion process opens the engine with.
///
/// Model calls and tools are activities registered on the engine's extension registry, native or Lua over native
/// capabilities; agent loops are Lua workflows that call them (Centurion's architecture, in products). `make_extensions` builds
/// the registry empty, and `add_agent_activity` adds the agent activity `centurion.agent@1` and `@2`, so the
/// Colours runtime, which builds its own registry from `make_extensions`, never serves it. The registry is passed to the runtime
/// even when empty, because a registry turns on the engine's contract-resolving host surfaces.
export module centurion.host;

import std;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.capabilities.agent_run;
import centurion.capabilities.anthropic_turn;
import centurion.host.recording;
import centurion.capabilities.store_capability;
import centurion.capabilities.store_read_capability;

namespace centurion::host {

/// The worker identity a Centurion process claims activity attempts under.
export inline constexpr std::string_view worker_id = "centurion";

/// Builds the registry that serves Centurion's activities, each registered and authorized.
/// @param on The executor the activities' attempts run on. It must outlive every runtime given the registry.
/// @return The registry, or the first registration's error.
export [[nodiscard]] auto make_extensions(engine::async::executor& on)
    -> std::expected<std::shared_ptr<engine::extension::registry>, engine::extension::error>;

/// Registers and authorizes the agent activity in its three versions, `centurion.agent@1`, `@2` and `@3`: Lua
/// activities over the one `agent.run` capability, which a runtime opened with `runtime_options` serves. Version 2's
/// code adds `contract = 2` to its input and version 3's `contract = 3`. Each call passes `unclear = "fail"`, so
/// an unclear once call fails with `effect_outcome_unknown` and never launches twice.
/// @param registry The registry to add it to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_agent_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// Registers and authorizes the workspace activity `centurion.workspace@1`: a Lua activity over the read-only
/// `workspace.changes` capability, which a runtime opened with `runtime_options` serves. It reads the root run's existing
/// worktree and creates none.
/// @param registry The registry to add it to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_workspace_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// Registers and authorizes the take activity `centurion.take@1`: a Lua activity over the `workspace.take` capability, which a
/// runtime opened with `runtime_options` serves. It brings the work an isolated agent call kept into the root run's shared
/// worktree, in the root's own store, and returns what it took. It is idempotent: the same take again finds the work there.
/// @param registry The registry to add it to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_take_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// Registers and authorizes the store activity `centurion.store@1`: a Lua activity over the `store.put`
/// capability, which a runtime opened with `runtime_options` serves. It writes one record to Centurion's own store under
/// the call's root run and returns once the write is committed. It is idempotent: the same record again changes nothing.
/// @param registry The registry to add it to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_store_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// Registers and authorizes the store-read activity `centurion.store-read@1`: a Lua activity over the
/// read-only `store.read` capability, which a runtime opened with `runtime_options` serves. It reads rows of Centurion's
/// store that the CLI wrote (a gate's answers, a run's steering notes) for the calling run, and writes nothing. It is
/// idempotent.
/// @param registry The registry to add it to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_store_read_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// Registers and authorizes the publish activities `centurion.publish-prepare@1` and `centurion.publish@1`: Lua activities over
/// the `git.publish` capability, which a runtime opened with `runtime_options` serves. The first prepares a publication of a
/// branch and pushes nothing; the second pushes the approved head and opens a draft pull request after a person approved the
/// gate that showed it. Both are safe to repeat.
/// @param registry The registry to add them to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_publish_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// Registers and authorizes the spec activity `centurion.store-document@1`: a Lua activity over the `store.document`
/// capability, which a runtime opened with `runtime_options` serves. Its `version` call reads one spec file of the root run's
/// existing worktree and records it, with the answers it gives, as a version in Centurion's store; its `batch` call returns a
/// comment batch the store holds for the calling run. It creates no worktree.
/// @param registry The registry to add it to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_store_document_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// Registers and authorizes the read activity `centurion.read_file@1`: a Lua activity over the
/// `workspace.read` capability, which a runtime opened with `runtime_options` serves. It reads one regular file of the
/// granted repository, never following a symbolic link, and writes nothing.
/// @param registry The registry to add it to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_read_file_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// Registers and authorizes the turn activity `centurion.turn@1`: a Lua activity over the `turn.call`
/// capability, which a runtime opened with `runtime_options` serves. It makes one model turn of headless Claude Code or
/// Codex with no tool of the vendor's own, in an empty directory, and returns the reply in content blocks.
/// @param registry The registry to add it to.
/// @return Success, or the registration's or authorization's error.
export [[nodiscard]] auto add_turn_activity(engine::extension::registry& registry)
    -> std::expected<void, engine::extension::error>;

/// The resolver of a root run's worktree, for `process.exec`'s root-run grant: the directory
/// `agent.run` makes or reuses for that root run, from the same settings. It names a path and checks nothing; the
/// capability checks the path on every call. Pass it to `centurion::process::install` for every runtime that evaluates
/// runs, with the same @p agent given to `runtime_options`.
/// @param agent Host settings of `agent.run`, as given to `runtime_options`.
/// @return A function from a root run's id to its worktree path, or none for an id that is not a UUID or when the
///         settings name no root.
export [[nodiscard]] auto worktree_resolver(capabilities::agent_run::options agent)
    -> std::function<std::optional<std::filesystem::path>(std::string_view)>;

/// Brings Centurion's store to this binary's version and records which engine database it belongs to. A host
/// that serves a database calls it once when it starts, so a served database always has a current
/// store and a CLI writer, which may not migrate under a daemon, finds one. It does nothing when the store is
/// disabled (`:memory:` with no `CENTURION_STORE`).
/// @param database The engine database the process serves.
/// @param store The store's settings, as `runtime_options` takes them.
/// @return Success, or the reason the store could not be opened or migrated: a store written by a newer Centurion, or one
///         that belongs to another engine database.
export [[nodiscard]] auto migrate_store(std::filesystem::path const& database, capabilities::store_capability::options store = {})
    -> std::expected<void, std::string>;

/// The runtime options a Centurion process opens the engine with.
/// @param database The SQLite file, or `:memory:`.
/// @param extensions The registry of activities the runtime serves.
/// @param agent Host settings of the `agent.run`, `workspace.changes` and `store.document` capabilities: the `claude` path
///        and the worktrees and evidence roots; an empty setting resolves from the environment.
/// @param store Where `store.put` writes and `store.document` writes versions and reads batches. By default the file is `store::environment_location(database)`: `$CENTURION_STORE`,
///        else `<stem>-store.db` beside @p database, and none for `:memory:`. A given file replaces it.
/// @param anthropic The `turn.call` vendor `anthropic`'s settings: the API key read once at start, the base URL
///        and a CA bundle; by default there is no key, so an `anthropic` turn is `backend_unavailable`.
/// @return The database, registry, worker identity, the `agent.run`, `workspace.changes`, `store.document`, `store.put` and
///         `store.read` capabilities, and a grant policy that reserves `session.run` for the controlled workflow and checks the
///         limits of `agent.run`, `workspace.changes`, `store.document`, `store.put` and `store.read` against their closed
///         schemas.
export [[nodiscard]] auto
runtime_options(std::filesystem::path const& database, std::shared_ptr<engine::extension::registry> extensions,
                capabilities::agent_run::options agent = {}, capabilities::store_capability::options store = {},
                capabilities::anthropic_turn::settings anthropic = {}) -> engine::runtime::runtime_options;

/// The runtime options of a replay runtime: `runtime_options` with `turn.call` answered from @p recordings by a
/// substitute labelled `replay`, and `agent.run` and `session.run` replaced by substitutes that fail `not_replayable`. Every
/// other capability (`workspace.read`, `workspace.changes`, `store.put` and the store's others) is as `runtime_options` has
/// it, and `process.exec` and `clock` are added by `centurion::process::install` as for any runtime. A grant of `session.run`,
/// which `runtime_options` refuses, is allowed here, because its substitute only refuses. No CLI is started and no connection
/// is made: the real `turn.call` is not in the runtime, so there is no `anthropic` key either. The database must be one made
/// for the replay, never one a daemon serves.
/// @param database The replay runtime's own SQLite file, or `:memory:`.
/// @param extensions The registry of activities the runtime serves.
/// @param recordings The recordings that answer the turns; shared, never changed.
/// @param agent Host settings of the capabilities that read a worktree.
/// @param store Where `store.put` writes and `model_calls` rows of replayed turns go, as `runtime_options` takes it.
/// @return The options.
export [[nodiscard]] auto
replay_runtime_options(std::filesystem::path const& database, std::shared_ptr<engine::extension::registry> extensions,
                       std::shared_ptr<recording::file const> recordings, capabilities::agent_run::options agent = {},
                       capabilities::store_capability::options store = {}) -> engine::runtime::runtime_options;

} // namespace centurion::host
