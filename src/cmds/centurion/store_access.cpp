/// @file
/// @brief How a command opens Centurion's store for writing (ADR-0094 section 0).
///
/// A command is a second process beside the daemon that serves the database. It migrates the store only when no daemon
/// serves the database; under a daemon it requires the store to be at this binary's version already, so a running older
/// daemon is never surprised by a schema it does not know. An action (a gate answer, a steering note, a spec batch, a ready
/// verdict, an actor change) it does not write at all under a daemon: `centuriond`'s operations write those, with the
/// actor's grant check (ADR-0102 section 6).
module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.transport;
import centurion.store;

namespace centurion::cmd::centurion {

auto open_store_writer(std::filesystem::path const& engine_database, store_write writes)
    -> std::expected<store::database, store::error> {
  auto const where = store::environment_location(engine_database);
  if (!where) {
    return std::unexpected(store::error(store::error_code::store_unavailable,
                                        "no store configured: the database is in memory and CENTURION_STORE is not set"));
  }
  auto const in_memory = engine_database.string() == ":memory:" || engine_database.string().starts_with("file:");
  auto const served    = in_memory ? std::nullopt : engine::transport::served_by(engine_database);
  if (served && writes == store_write::action) {
    return std::unexpected(store::error(
        store::error_code::daemon_serves,
        std::format("database is served by pid {}: an action on a run or an actor goes through its centurion.* operation, "
                    "never a direct store write",
                    *served)));
  }
  return store::open_writer(*where, store::identity_of(engine_database),
                            served ? store::migration_mode::require : store::migration_mode::apply);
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
