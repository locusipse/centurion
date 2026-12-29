/// @file
/// @brief The one place Centurion's commands connect to a daemon, so that none asks a daemon of another database schema
/// anything. `serve status` and `serve stop`, which work with a daemon of any version, connect in `centurion.daemon`.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.client;
import centurion.engine.store;

namespace centurion::cmd::centurion {

auto open_daemon(std::filesystem::path const& database, engine::client::connect_options const& connect)
    -> std::expected<engine::client::connection, engine::client::error> {
  auto joined = engine::client::connection::open(engine::client::daemon_socket(database), connect);
  if (!joined) {
    return joined;
  }
  auto const compatible = engine::client::check_compatible(
      *joined, engine::client::start_options{.database_ = database, .command_ = {}, .schema_ = engine::store::schema_version()});
  if (!compatible) {
    return std::unexpected(compatible.error());
  }
  return joined;
}

auto start_daemon(engine::client::start_options options) -> std::expected<engine::client::connection, engine::client::error> {
  options.schema_ = engine::store::schema_version();
  return engine::client::start_or_join(options);
}

} // namespace centurion::cmd::centurion
