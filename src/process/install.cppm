/// @file
/// @brief Registers Centurion's process capabilities and the `centurion.check@1` and `centurion.commit@1` activities on a
/// runtime's options.
///
/// One call adds everything this module contributes to a process: the Lua activity over `process.exec`, the `process.exec`
/// and `clock` capabilities, and the check of their grants at root start. It adds to what the options already hold and
/// never replaces it, so another feature's capabilities and grant policy stay in force.
export module centurion.process.install;

import std;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.process.exec;

namespace centurion::process {

/// The qualified name of the check activity.
export inline constexpr std::string_view check_activity = "centurion.check@1";

/// The Lua memory ceiling of one `centurion.check@1` attempt: 64 MiB.
export inline constexpr std::size_t check_memory_bytes = std::size_t{64} * 1024U * 1024U;

/// The digest of the text that stands for `centurion.check@1`'s input schema. A change to it is a new activity version: a
/// field a call may leave out is added to the activity without changing the text.
/// @return Lowercase hexadecimal SHA-256.
export [[nodiscard]] auto check_input_schema_digest() -> std::string;

/// The digest of `centurion.check@1`'s result schema. A change to it is a new activity version.
/// @return Lowercase hexadecimal SHA-256.
export [[nodiscard]] auto check_result_schema_digest() -> std::string;

/// The qualified name of the commit activity.
export inline constexpr std::string_view commit_activity = "centurion.commit@1";

/// The digest of `centurion.commit@1`'s input schema. A change to it is a new activity version.
/// @return Lowercase hexadecimal SHA-256.
export [[nodiscard]] auto commit_input_schema_digest() -> std::string;

/// The digest of `centurion.commit@1`'s result schema. A change to it is a new activity version.
/// @return Lowercase hexadecimal SHA-256.
export [[nodiscard]] auto commit_result_schema_digest() -> std::string;

/// Registers and authorizes `centurion.check@1` and `centurion.commit@1` on @p registry, appends the `process.exec` and `clock`
/// capabilities to `options.capabilities_`, and adds their grant checks to `options.grant_policy_` so that the previous policy
/// runs first and then every `process.exec` and `clock` grant is checked.
/// @param registry The registry the options serve. It must be the registry in `options.extensions_`.
/// @param options The runtime composition to extend.
/// @param exec How `process.exec` is built. A runtime that evaluates runs sets `worktree_for_root_run_` (the host's
///        `worktree_resolver`), or every call fails with `home_unavailable`: the run's `HOME` is made beside the place the
///        resolver names, whichever form the grant's worktree takes, and a grant of `worktree: {"root_run": true, ...}`
///        needs the resolver for the worktree itself.
/// @return Success, or the registry's refusal. On failure the options are unchanged.
export [[nodiscard]] auto install(engine::extension::registry& registry, engine::runtime::runtime_options& options,
                                  exec::options exec = {}) -> std::expected<void, engine::extension::error>;

} // namespace centurion::process
