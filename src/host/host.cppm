/// @file
/// @brief Centurion's composition of centurion-engine: the registry of Centurion's activities, and the runtime
/// options a Centurion process opens the engine with.
///
/// Model calls and tools are activities registered on the engine's extension registry, native or Lua over native
/// capabilities; agent loops are Lua workflows that call them (docs/architecture.md). `make_extensions` is where each
/// activity is registered as the construction plan adds it. Until the first one (step 2) the registry is empty; it is
/// still passed to the runtime, because a registry turns on the engine's contract-resolving host surfaces.
export module centurion.host;

import std;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.runtime;

namespace centurion::host {

/// The worker identity a Centurion process claims activity attempts under.
export inline constexpr std::string_view worker_id = "centurion";

/// Builds the registry that serves Centurion's activities, each registered and authorized.
/// @param on The executor the activities' attempts run on. It must outlive every runtime given the registry.
/// @return The registry, or the first registration's error.
export [[nodiscard]] auto make_extensions(engine::async::executor& on)
    -> std::expected<std::shared_ptr<engine::extension::registry>, engine::extension::error>;

/// The runtime options a Centurion process opens the engine with.
/// @param database The SQLite file, or `:memory:`.
/// @param extensions The registry of activities the runtime serves.
/// @return The options: the database, the registry and Centurion's worker identity; every other option is the
///         engine's default.
export [[nodiscard]] auto runtime_options(std::filesystem::path const&                 database,
                                          std::shared_ptr<engine::extension::registry> extensions)
    -> engine::runtime::runtime_options;

} // namespace centurion::host
