/// @file
/// @brief The bundles a database holds, read from a private copy of it, so that the database is neither written nor migrated.
export module centurion.host.installed_bundles;

import std;
import centurion.host.tool_changes;

export namespace centurion::host::installed_bundles {

/// A run that has not ended.
struct waiting {
  std::string run_;    ///< Its id.
  std::string status_; ///< Where it stands, such as `waiting_user`.
};

/// One installed bundle, with what a run of it is read from.
struct bundle {
  std::string                         name_;      ///< Its name.
  std::uint64_t                       version_{}; ///< Its version.
  std::string                         state_;     ///< `installed`, `published` or `retired`.
  std::string                         digest_;    ///< Of its contents, as `bundle list --json` gives it.
  std::string                         manifest_;  ///< The stored manifest; empty for one installed before manifests.
  std::vector<tool_changes::lua_file> files_;     ///< The entry and its own modules.
  std::string                         library_;   ///< The copy of the workflow library it runs with, or empty.
  std::vector<waiting>                waiting_{}; ///< Its runs that have not ended.
};

/// Whether the database could be looked into.
enum class outcome : std::uint8_t {
  read,        ///< Its bundles are listed.
  no_database, ///< There is no database, so nothing is installed.
  not_checked, ///< There is one, or may be, and what it holds is unknown.
};

/// What a database holds.
struct inventory {
  outcome             outcome_{outcome::not_checked}; ///< Whether it was read.
  std::string         database_;                      ///< The file.
  std::string         why_;                           ///< Why it was not read.
  bool                older_{};                       ///< Made by an earlier release: its schema is behind this program's.
  std::vector<bundle> bundles_;                       ///< Those that admit a run, and retired ones with a run that waits.
};

/// Reads the bundles of a database. The file is read with SQLite's backup into a folder of this process's own, which is
/// removed again; only that copy is opened by the engine. It works beside a daemon.
/// @param database The database as a command would use it.
/// @return The bundles, or why they were not read.
[[nodiscard]] auto read(std::filesystem::path const& database) -> inventory;

} // namespace centurion::host::installed_bundles
