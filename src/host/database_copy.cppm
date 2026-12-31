module;

export module centurion.host.database_copy;

import std;

/// Copies of the engine database and Centurion's store, and putting one back. The files are read with SQLite's backup and
/// replaced whole; nothing here opens them through the engine, so no migration is applied. No file is replaced or removed
/// before what stands is in a checked copy.
export namespace centurion::host::database_copy {

/// The files an invocation selects.
struct selection {
  std::filesystem::path database_{};    ///< The engine database, links followed.
  std::filesystem::path store_{};       ///< Centurion's store, links followed.
  std::filesystem::path named_{};       ///< The database as named, absolute: what a caller's lock files go by.
  std::filesystem::path named_store_{}; ///< The store as named.
};

/// Why a command was refused or failed.
enum class code : std::uint8_t {
  busy,            ///< A daemon or a run is at work on the database.
  no_database,     ///< There is no file to copy.
  exists,          ///< The folder to write is there already.
  no_room,         ///< A filesystem has too little free space.
  not_a_copy,      ///< The folder is not a finished copy of a known format.
  damaged,         ///< A file is not what the copy records, or does not pass SQLite's check.
  other_files,     ///< The copy was made of other files.
  other_centurion, ///< The copy was made for another Centurion.
  unfinished,      ///< A restore was interrupted.
  failed,          ///< Anything else.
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

/// What a finished copy says of itself (`copy.json`, `centurion.db-copy.v1`).
struct manifest {
  std::filesystem::path folder_{};     ///< Where it is.
  std::string           of_{};         ///< The Centurion that had been using the files.
  std::string           written_by_{}; ///< The Centurion that wrote the copy.
  std::string           made_{};       ///< When, in UTC.
  std::vector<record>   files_{};      ///< The database, then the store.
  bool                  half_{};       ///< Set aside from an unfinished restore: it is never put back by itself.
};

/// What a check of a sound copy found beside it.
struct checked {
  manifest    copy_{};     ///< The copy.
  std::string no_room_{};  ///< What is short when there is no room to put it back now; empty when there is.
  std::string standing_{}; ///< `sound`, `damaged`, `unknown` or `none`: what stands, which a restore must copy first.
};

/// A restore that was begun and not finished.
struct journal {
  std::filesystem::path from_{};      ///< The copy that was being put back.
  std::string           for_{};       ///< Its Centurion.
  std::filesystem::path set_aside_{}; ///< What stood before the first file was replaced; empty when nothing did.
  std::string           standing_{};  ///< Its Centurion.
  std::filesystem::path file_{};      ///< The note of it; set when read.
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
  /// Told each step of a restore (`set-aside`, `staged`, `journal`, `checkpointed`,
  /// `cleared`, `replaced`); `false` stops there, as a kill would.
  std::function<bool(std::string_view)> reached_{};
};

/// What `restore` is asked.
struct request {
  std::filesystem::path from_{};       ///< The copy.
  std::string           for_{};        ///< The Centurion it is to be given to.
  std::string           standing_{};   ///< The Centurion that has been using what stands.
  std::filesystem::path keep_aside_{}; ///< A new folder for what stands.
  std::string           written_by_{}; ///< This Centurion.
};

/// The name of a code, as `error: <name>: ...` and the documents give it.
/// @param which The code.
/// @return Its name.
[[nodiscard]] auto code_name(code which) -> std::string_view;

/// The files a database path selects, with the store from `CENTURION_STORE` or beside it.
/// @param database The database every command would use.
/// @return The files; or why it names none, as `:memory:`.
[[nodiscard]] auto select(std::filesystem::path const& database) -> std::expected<selection, failure>;

/// Copies the database and the store into a new folder, and checks the copy. A failure leaves no folder.
/// @param files The files.
/// @param to The folder, which must not exist.
/// @param of The Centurion that has been using the files.
/// @param written_by This Centurion.
/// @param locks Locks the caller holds; the others are taken.
/// @param probe For tests.
/// @return What `copy.json` says.
[[nodiscard]] auto copy(selection const& files, std::filesystem::path const& to, std::string_view of, std::string_view written_by,
                        caller_locks const& locks = {}, probes const& probe = {}) -> std::expected<manifest, failure>;

/// One database, as it stands, in a new file: SQLite's backup of a connection that may only read, beside whatever is at
/// work. Nothing of @p database is changed and no lock of a daemon is taken.
/// @param database The file.
/// @param to The new file, which must not exist.
/// @return Nothing, or why it cannot be read.
[[nodiscard]] auto snapshot(std::filesystem::path const& database, std::filesystem::path const& to)
    -> std::expected<void, failure>;

/// Whether a copy is sound and belongs to these files, without changing anything.
/// @param files The files.
/// @param from The copy.
/// @param for_version The Centurion it is to be given to.
/// @param probe For tests.
/// @return The copy, with the room and what stands; or why it cannot be put back.
[[nodiscard]] auto check(selection const& files, std::filesystem::path const& from, std::string_view for_version,
                         probes const& probe = {}) -> std::expected<checked, failure>;

/// Puts a copy back, after copying what stands into `keep_aside_`.
/// @param files The files.
/// @param asked The copy, the versions and the folder for what stands.
/// @param locks Locks the caller holds; the others are taken.
/// @param probe For tests.
/// @return The folder what stood is in, empty when nothing stood; or why the restore did not end.
[[nodiscard]] auto restore(selection const& files, request const& asked, caller_locks const& locks = {}, probes const& probe = {})
    -> std::expected<std::filesystem::path, failure>;

/// The journal file of a database.
/// @param database The database as named.
/// @return `<database>.restore.json`, beside the file the name leads to, so that every name of it finds it.
[[nodiscard]] auto journal_file(std::filesystem::path const& database) -> std::filesystem::path;

/// The restore that is unfinished.
/// @param database The database as named, absolute.
/// @return It, or nothing; or why the journal cannot be read.
[[nodiscard]] auto unfinished(std::filesystem::path const& database) -> std::expected<std::optional<journal>, failure>;

/// The words that say how to finish or undo an unfinished restore.
/// @param owed It.
/// @return The words.
[[nodiscard]] auto advice(journal const& owed) -> std::string;

/// A copy as `centurion.db-copy.v1`.
/// @param copied The copy.
/// @return The JSON text.
[[nodiscard]] auto to_json(manifest const& copied) -> std::string;

} // namespace centurion::host::database_copy
