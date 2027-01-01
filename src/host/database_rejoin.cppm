module;

export module centurion.host.database_rejoin;

import std;
import centurion.host.database_copy;

/// Making Centurion's store belong to the engine database beside it again, after both were moved or copied. The store names
/// its database by path; this compares the two by content and writes the new path. It refuses where a run could then be
/// worked on in two places: one unfinished in this database that the database at the remembered path also holds. That one,
/// and this one before the write, are only read.
export namespace centurion::host::database_rejoin {

/// A run of the database at hand that has not ended.
struct run {
  std::string   id_{};        ///< Which.
  std::string   root_{};      ///< The root of its tree.
  std::string   workflow_{};  ///< Its workflow's name.
  std::uint64_t version_{};   ///< The workflow's version.
  std::string   state_{};     ///< The engine's status.
  std::string   principal_{}; ///< Who owns it; empty when the database names nobody.
};

/// A run unfinished here that the database at the remembered path holds too.
struct shared_run {
  run         here_{};  ///< It, as it is here.
  std::string there_{}; ///< Its status there.
};

/// Why nothing may be written.
struct refusal {
  std::string code_{};    ///< Which.
  std::string message_{}; ///< In words, with the ways out.
};

/// What was found, and what was done.
struct report {
  std::string             database_{};      ///< The database, as the store will name it.
  std::string             store_{};         ///< The store's file.
  std::string             remembered_{};    ///< The database the store names; empty when it names none.
  std::string             state_{};         ///< `belongs`, `other_database`, `unnamed` or `no_store`.
  std::string             would_{};         ///< `rewrite`, `nothing` or `refused`.
  bool                    done_{};          ///< Whether this call wrote the path.
  bool                    held_{};          ///< Whether a daemon or a run holds the database.
  bool                    compared_{};      ///< Whether there was a database at the remembered path to compare with.
  std::string             at_remembered_{}; ///< `nothing`, `engine_database` or `not_engine_database`; empty when not looked at.
  bool                    old_held_{};      ///< Whether a daemon or a run holds that one.
  std::size_t             missing_{};       ///< How many of the runs the store names are not in this database.
  std::size_t             uncompared_{};    ///< Unfinished runs here, where nothing at the remembered path holds runs.
  bool                    label_unknown_{}; ///< Whether this call marked the store's record of versions as not to be trusted.
  std::optional<refusal>  refusal_{};       ///< Set when `would_` is `refused`.
  std::vector<run>        unfinished_{};    ///< Every unfinished run, of every principal.
  std::vector<shared_run> shared_{};        ///< Those the database at the remembered path holds too.
};

/// Looks at the database and its store and, unless @p only_check, writes the path where that may be done.
/// @param files The files.
/// @param only_check Whether to change nothing: no file is then written or made.
/// @param own_version This program's version.
/// @param locks Locks the caller holds; the others are taken for a write.
/// @return What was found, a refusal included; or a failure where nothing could be read.
[[nodiscard]] auto rejoin(database_copy::selection const& files, bool only_check, std::string_view own_version,
                          database_copy::caller_locks const& locks = {}) -> std::expected<report, database_copy::failure>;

/// A report as `centurion.db-rejoin.v1`.
/// @param found The report.
/// @return The JSON text.
[[nodiscard]] auto to_json(report const& found) -> std::string;

} // namespace centurion::host::database_rejoin
