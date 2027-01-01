module;

export module centurion.host.database_copy;

import std;

/// Backups of the engine database and Centurion's store, and putting one back. The files are read with SQLite's backup and
/// replaced whole; nothing here opens them through the engine, so no migration is applied. No file is replaced or removed
/// before what stands is in a checked copy.
export namespace centurion::host::database_copy {

/// The files an invocation selects.
struct selection {
  std::filesystem::path database_{};    ///< The engine database, links followed.
  std::filesystem::path store_{};       ///< Centurion's store, links followed.
  std::filesystem::path named_{};       ///< The database as named, absolute: what a caller's lock files go by.
  std::filesystem::path named_store_{}; ///< The store as named.
  std::string           option_{};      ///< What a command line names the database with, such as `--database x `, or empty.
};

/// Why a command was refused or failed.
enum class code : std::uint8_t {
  busy,                ///< A daemon or a run is at work on the database.
  no_database,         ///< There is no file to copy.
  exists,              ///< The folder to write is there already.
  no_room,             ///< A filesystem has too little free space.
  not_a_copy,          ///< The folder is not a finished backup of a known format.
  damaged,             ///< A file is not what the copy records, or does not pass SQLite's check.
  other_files,         ///< The copy was made of other files.
  no_backup,           ///< No backup of these files can be put back.
  several,             ///< More than one backup could be meant.
  unconfirmed,         ///< The backup is of another version and nobody said yes.
  unfinished,          ///< A restore was interrupted.
  failed,              ///< Anything else.
  unreadable,          ///< A database or store cannot be read.
  not_engine_database, ///< The file is a database, but not one of the engine.
};

/// A refusal or failure.
struct failure {
  code        code_{};    ///< Which.
  std::string message_{}; ///< In words.
};

/// One of the two files in a copy.
struct record {
  std::string           name_{};   ///< Its name in the folder: `engine.db` or `store.db`.
  std::filesystem::path from_{};   ///< The file it was made of.
  std::uint64_t         bytes_{};  ///< The copy's size; 0 when there was no file.
  std::string           sha256_{}; ///< The copy's SHA-256; empty when there was no file.
};

/// What a finished backup says of itself (`copy.json`, `centurion.db-backup.v1`).
struct manifest {
  std::filesystem::path folder_{};      ///< Where it is.
  std::string           version_{};     ///< The Centurion that last used the files, or `unknown`.
  std::string           written_by_{};  ///< The Centurion that wrote the backup.
  std::string           made_{};        ///< When, in UTC.
  std::string           database_id_{}; ///< When the engine database was begun.
  std::string           store_id_{};    ///< When the store was begun.
  std::string           store_mark_{};  ///< The store's random mark; empty from a store that had none yet.
  std::vector<record>   files_{};       ///< The database, then the store.
  bool                  set_aside_{};   ///< What stood before a restore, not a backup.
  bool                  half_{};        ///< Set aside from an unfinished restore: its files may be of different times.
};

/// What a check of a sound backup found beside it.
struct checked {
  manifest    copy_{};     ///< The backup.
  std::string no_room_{};  ///< What is short when there is no room to put it back now; empty when there is.
  std::string standing_{}; ///< `sound`, `damaged`, `unknown` or `none`: what stands, which a restore must copy first.
};

/// A restore that was begun and not finished.
struct journal {
  std::filesystem::path from_{};       ///< The copy that was being put back.
  std::string           for_{};        ///< Its Centurion.
  std::filesystem::path set_aside_{};  ///< What stood before the first file was replaced; empty when nothing did.
  std::string           standing_{};   ///< Its Centurion.
  std::filesystem::path file_{};       ///< The note of it; set when read.
  std::filesystem::path moved_from_{}; ///< Where the files were when it began, when they were moved since.
};

/// Open descriptors of the two lock files that a caller holds and passes on.
struct caller_locks {
  std::optional<int> serve_{}; ///< Of `<database>.serve.lock`.
  std::optional<int> work_{};  ///< Of `<database>.centuriond.lock`.
};

/// What a test replaces.
struct probes {
  /// The bytes free for a new file in a folder; the filesystem's own figure when unset.
  std::function<std::uint64_t(std::filesystem::path const&)> free_{};
  /// Told each file copied (`copied`) and each step of a restore (`set-aside`, `staged`, `journal`, `checkpointed`,
  /// `cleared`, `replaced`); `false` stops there, as a kill would.
  std::function<bool(std::string_view)> reached_{};
};

/// The name of a code, as `error: <name>: ...` and the documents give it.
/// @param which The code.
/// @return Its name.
[[nodiscard]] auto code_name(code which) -> std::string_view;

/// The locks of a daemon and of a run without one, held while this lives.
struct quiet_hold {
  std::shared_ptr<void> held_{}; ///< Releases them.
};

/// Takes the locks a backup takes, so that no daemon and no run without one holds the database. Makes the lock files that
/// are not there.
/// @param files The files.
/// @param locks Locks the caller holds; the others are taken.
/// @return The hold, or `busy`, or `failed`.
[[nodiscard]] auto hold_quiet(selection const& files, caller_locks const& locks) -> std::expected<quiet_hold, failure>;

/// Looks at the descriptors a caller passed, taking no lock: each is open on its lock file, and where that file is held it
/// is the caller that holds it.
/// @param files The files.
/// @param locks The descriptors.
/// @return Nothing, or `failed` or `busy`.
[[nodiscard]] auto check_locks(selection const& files, caller_locks const& locks) -> std::expected<void, failure>;

/// Whether a store's record of versions, whose newest is @p label, can still be right for the database at @p database: it
/// names this program, or the schema is none that a version with no record would not have left.
/// @param database The engine database, which the caller has to itself.
/// @param label The newest version recorded.
/// @param own This program's version.
/// @return Whether it holds.
[[nodiscard]] auto record_holds(std::filesystem::path const& database, std::string_view label, std::string_view own) -> bool;

/// The files a database path selects, with the store from `CENTURION_STORE` or beside it.
/// @param database The database every command would use.
/// @return The files; or why it names none, as `:memory:`.
[[nodiscard]] auto select(std::filesystem::path const& database) -> std::expected<selection, failure>;

/// The folder the backups of these files are in: `backups/<database>/` beside the database.
/// @param files The files.
/// @return It.
[[nodiscard]] auto backups_folder(selection const& files) -> std::filesystem::path;

/// The version of Centurion that last used the files: the last one written into the store; without any, 0.4.0, which
/// writes none, when neither file has a newer migration than it applies; else `unknown`.
/// @param files The files.
/// @return The version.
[[nodiscard]] auto standing_version(selection const& files) -> std::string;

/// The version of Centurion that used the files last, which may be older than the newest that ever did; `unknown` where
/// there is no database or `standing_version` cannot tell. Nothing is written.
/// @param files The files.
/// @return The version.
[[nodiscard]] auto last_version(selection const& files) -> std::string;

/// Whether the engine's database lacks a migration of this program, so that opening it through a runtime changes it.
/// @param database The file.
/// @return Whether it does, or why that cannot be told.
[[nodiscard]] auto behind(std::filesystem::path const& database) -> std::expected<bool, failure>;

/// What stands, read without changing it: `sound`, `damaged`, `unknown` or `none`.
/// @param files The files.
/// @return It.
[[nodiscard]] auto standing(selection const& files) -> std::string;

/// Copies the database and the store into the next folder of `backups_folder`, and checks the copy. A failure leaves no
/// folder.
/// @param files The files.
/// @param written_by This Centurion.
/// @param locks Locks the caller holds; the others are taken.
/// @param probe For tests.
/// @return What `copy.json` says.
[[nodiscard]] auto backup(selection const& files, std::string_view written_by, caller_locks const& locks = {},
                          probes const& probe = {}) -> std::expected<manifest, failure>;

/// One database, as it stands, in a new file: SQLite's backup of a connection that may only read, beside whatever is at
/// work. Nothing of @p database is changed and no lock of a daemon is taken.
/// @param database The file.
/// @param to The new file, which must not exist.
/// @return Nothing, or why it cannot be read.
[[nodiscard]] auto snapshot(std::filesystem::path const& database, std::filesystem::path const& to)
    -> std::expected<void, failure>;

/// An older backup that was looked at after a new one was made.
struct older_backup {
  manifest    backup_{};  ///< Which.
  bool        removed_{}; ///< Whether it is gone.
  std::string why_{};     ///< Why it was kept; empty when removed.
};

/// Removes the older backups that @p newest certainly replaces: it passes its check, both were made of the same database
/// and store, it holds all of the older one (every engine row by key, every store row), and it is of the same version, or
/// backups of two newer versions are there. Everything else is kept. What was set aside is never removed. No daemon may be at
/// work, so it takes the locks a backup does.
/// @param files The files.
/// @param newest The backup just made.
/// @param locks Locks the caller holds; the others are taken.
/// @return What became of each older backup, the newest first; or why none was looked at.
[[nodiscard]] auto prune(selection const& files, manifest const& newest, caller_locks const& locks = {})
    -> std::expected<std::vector<older_backup>, failure>;

/// The finished folders of `backups_folder`, backups and set aside, the newest first.
/// @param files The files.
/// @return Them.
[[nodiscard]] auto kept(selection const& files) -> std::vector<manifest>;

/// Those of `kept` that a restore may take without being told: backups of these files, of a known version.
/// @param files The files.
/// @return Them, the newest first.
[[nodiscard]] auto candidates(selection const& files) -> std::vector<manifest>;

/// Whether a folder is sound and belongs to these files, without changing anything.
/// @param files The files.
/// @param from The folder.
/// @param probe For tests.
/// @return The folder, with the room and what stands; or why it cannot be put back.
[[nodiscard]] auto check(selection const& files, std::filesystem::path const& from, probes const& probe = {})
    -> std::expected<checked, failure>;

/// Puts a backup back, after setting aside what stands.
/// @param files The files.
/// @param from The folder.
/// @param written_by This Centurion.
/// @param locks Locks the caller holds; the others are taken.
/// @param probe For tests.
/// @return The folder what stood is in, empty when nothing stood; or why the restore did not end.
[[nodiscard]] auto restore(selection const& files, std::filesystem::path const& from, std::string_view written_by,
                           caller_locks const& locks = {}, probes const& probe = {})
    -> std::expected<std::filesystem::path, failure>;

/// The journal file of a database.
/// @param database The database as named.
/// @return `<database>.restore.json`, beside the file the name leads to, so that every name of it finds it.
[[nodiscard]] auto journal_file(std::filesystem::path const& database) -> std::filesystem::path;

/// The restore that is unfinished.
/// @param database The database as named, absolute.
/// @return It, or nothing; or why the journal cannot be read.
[[nodiscard]] auto unfinished(std::filesystem::path const& database) -> std::expected<std::optional<journal>, failure>;

/// The lock between a restore and the commands that open the database, held while it lives.
struct use_hold {
  std::shared_ptr<void> held_{}; ///< Releases it.
};

/// Takes the lock at `<database>.use.lock`: shared by a command that opens the database, alone by a restore. A command
/// asks what a restore changes only after it holds it, so that none comes between.
/// @param database The file.
/// @param alone Whether nobody else may hold it.
/// @param wait How long to wait for the others.
/// @return The hold, empty where no lock file can be made because there is no folder, or `busy`, or `failed`.
[[nodiscard]] auto hold_use(std::filesystem::path const& database, bool alone, std::chrono::milliseconds wait)
    -> std::expected<use_hold, failure>;

/// The words that say how to finish or undo an unfinished restore.
/// @param owed It.
/// @param option What a command line names the database with, as `selection::option_`; empty for the one a command takes by
/// itself.
/// @return The words.
[[nodiscard]] auto advice(journal const& owed, std::string_view option = {}) -> std::string;

/// A backup as `centurion.db-backup.v1`.
/// @param copied The backup.
/// @param older What became of the older ones, given as `removed` and `kept`; without it, neither is written.
/// @return The JSON text.
[[nodiscard]] auto to_json(manifest const& copied, std::vector<older_backup> const* older = nullptr) -> std::string;

} // namespace centurion::host::database_copy
