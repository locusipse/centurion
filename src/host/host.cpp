/// @file
/// @brief Centurion's activity registry and runtime options.
module centurion.host;

import std;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::host {

auto make_extensions(engine::async::executor& /*on*/)
    -> std::expected<std::shared_ptr<engine::extension::registry>, engine::extension::error> {
  // No activity yet: the model-call activity is substrate roadmap step 2, the tool-call activity step 3.
  return std::make_shared<engine::extension::registry>();
}

auto runtime_options(std::filesystem::path const& database, std::shared_ptr<engine::extension::registry> extensions)
    -> engine::runtime::runtime_options {
  return engine::runtime::runtime_options{
      .database_     = {.path_ = database.string()},
      .extensions_   = std::move(extensions),
      .worker_id_    = std::string(worker_id),
      .grant_policy_ = [](std::string_view,
                          std::span<const engine::store::capability_grant> grants) -> std::expected<void, std::string> {
        for (auto const& grant : grants) {
          if (grant.capability_ == "session.run") {
            return std::unexpected("session.run is reserved for the Centurion session workflow");
          }
        }
        return {};
      }};
}

} // namespace centurion::host
