/// @file
/// @brief How a command opens Centurion's store for writing (ADR-0094 section 0).
///
/// A command is a second process beside the daemon that serves the database. It migrates the store only when no daemon
/// serves the database; under a daemon it requires the store to be at this binary's version already, so a running older
/// daemon is never surprised by a schema it does not know.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.transport;
import centurion.store;

namespace centurion::cmd::centurion {

auto open_store_writer(std::filesystem::path const& engine_database) -> std::expected<store::database, store::error> {
  auto const where = store::environment_location(engine_database);
  if (!where) {
    return std::unexpected(store::error(store::error_code::store_unavailable,
                                        "no store configured: the database is in memory and CENTURION_STORE is not set"));
  }
  auto const in_memory = engine_database.string() == ":memory:" || engine_database.string().starts_with("file:");
  auto const mode =
      !in_memory && engine::transport::served_by(engine_database) ? store::migration_mode::require : store::migration_mode::apply;
  return store::open_writer(*where, store::identity_of(engine_database), mode);
}

auto store_exit_code(store::error const& failure) -> engine::commands::exit_code {
  switch (failure.code()) {
  case store::error_code::version_skew:
  case store::error_code::store_mismatch:
  case store::error_code::migration_required:
    return engine::commands::exit_code::usage;
  default:
    return engine::commands::exit_code::failure;
  }
}

} // namespace centurion::cmd::centurion
