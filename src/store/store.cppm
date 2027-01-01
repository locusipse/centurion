/// @file
/// @brief Centurion's own SQLite store: the file, its migration series, the
/// identity that ties it to one engine database, the records of the plan, the gates, the steering notes and the spec
/// (versions, comment batches, comments and answers), the actors and their action grants, and the action
/// records that name who acted on a run under which grant, and the ready verdicts.
///
/// The store is a file of its own beside the engine's database. It has its own version table, `_centurion_migrations`,
/// and its own connection. Its rows name engine objects by identifier only: nothing here reads an engine table,
/// attaches the engine's file or calls the engine's migrator. A writer pre-creates an absent file at mode 0600 and
/// records which engine database the store belongs to; a reader never creates, migrates or changes anything.
export module centurion.store;

import std;
import centurion.engine.error;
import centurion.engine.store.sqlite;

namespace centurion::store {

/// The version table of Centurion's migrations.
export inline constexpr std::string_view migrations_table = "_centurion_migrations";
/// The environment variable that names the store's file.
export inline constexpr std::string_view location_variable = "CENTURION_STORE";

/// Stable classification of store failures.
export enum class error_code {
  invalid_input,         ///< A record or an identifier breaks the bounds of its kind.
  record_conflict,       ///< A record already exists under its key with different content. Not retryable.
  too_many_batches,      ///< A root run already holds the most comment batches (`max_batches_per_root`).
  ambiguous_conductor,   ///< More than one conductor of a root run recorded spec versions and none was named.
  store_unavailable,     ///< The file cannot be created or opened, or no store is configured.
  version_skew,          ///< The file records a migration this binary does not know, or one it changed.
  migration_failed,      ///< A migration could not be applied.
  storage,               ///< SQLite rejected an operation, or a stored record is not what its writer made.
  store_mismatch,        ///< The store belongs to another engine database than the one the caller serves.
  migration_required,    ///< The store is not at this binary's version and this caller may not migrate it.
  actor_not_found,       ///< No actor maps from the principal or bundle, or none has the name.
  not_granted,           ///< The actor does not hold the action it asked to take.
  daemon_serves,         ///< A daemon serves the engine database, and only its operations write this record.
  publication_not_shown, ///< A gate that shows a publication does not hold the publication's block in its summary.
};

/// The store's classified error.
export using error = engine::error::basic_error<error_code>;

/// Returns the name of @p code in `snake_case`, such as `store_unavailable`: what a log record or a metric carries in place
/// of the error's message, which can hold a file path or a statement.
/// @param code The code.
/// @return Its name.
export [[nodiscard]] auto code_name(error_code code) -> std::string_view;

/// A connection to Centurion's store.
export using database = engine::store::sqlite::database;

/// Where the store's file lives, from the engine's database path and the value of `CENTURION_STORE`: that value when it
/// is not empty, otherwise the engine file's directory plus its stem and `-store.db`. Both are made absolute. An engine
/// database of `:memory:` (or an empty path) with no `CENTURION_STORE` has no store.
/// @param engine_database The engine's database path, as the engine resolves it.
/// @param configured The value of `CENTURION_STORE`; empty when it is unset.
/// @return The path, or empty when the store is disabled.
export [[nodiscard]] auto location(std::filesystem::path const& engine_database, std::string_view configured)
    -> std::optional<std::filesystem::path>;

/// The store's location with `CENTURION_STORE` read from the process environment.
/// @param engine_database The engine's database path.
/// @return The path, or empty when the store is disabled.
export [[nodiscard]] auto environment_location(std::filesystem::path const& engine_database)
    -> std::optional<std::filesystem::path>;

/// The embedded migration scripts, `NNNN_name.up.sql` and `.down.sql`, in file-name order.
/// @return The scripts.
export [[nodiscard]] auto migration_files() -> std::span<engine::store::sqlite::migration_file const>;

/// Applies every pending migration to @p target and checks that all are applied. The engine's migrator reads the
/// applied versions outside its transaction, so two first openers of one file can both try version 1 and one fails; a
/// failed run is retried once, and accepted only when every migration then shows as applied. An applied version this
/// binary does not know, or one whose script changed, is `version_skew`: the file is left as it is.
/// @param target An open connection to the store.
/// @return Success, or `version_skew` or `migration_failed`.
export auto migrate(database& target) -> std::expected<void, error>;

/// What a writer does about the store's schema when it opens the store.
export enum class migration_mode {
  apply,   ///< Migrate to this binary's version. The host, and a command when no daemon serves the database.
  require, ///< Never migrate: the store must be at this binary's version already, else `migration_required`.
};

/// The text that names an engine database in the store's identity row: its absolute path with symbolic links resolved
/// as far as the path exists, or the text itself for `:memory:` and a `file:` URI.
/// @param engine_database The engine's database path, as the engine resolves it.
/// @return The identity.
export [[nodiscard]] auto identity_of(std::filesystem::path const& engine_database) -> std::string;

/// Gives the newest version ever written by `record_use`, by its numbers, not by when it was written: files a newer
/// Centurion has used stay its own.
export inline constexpr char const* newest_version_query =
    "select version from version_uses order by cast(version as integer) desc, "
    "cast(substr(version, instr(version || '.', '.') + 1) as integer) desc, "
    "cast(substr(substr(version, instr(version || '.', '.') + 1), "
    "instr(substr(version, instr(version || '.', '.') + 1) || '.', '.') + 1) as integer) desc limit 1";

/// Gives the version whose use `record_use` wrote last: the order of the rows is the order in which the versions took the
/// store over.
export inline constexpr char const* last_version_query = "select version from version_uses order by id desc limit 1";

/// Whether @p version is the one `record_use` wrote last, read without migrating.
/// @param path The store's file.
/// @param version The Centurion.
/// @return Whether it did.
export [[nodiscard]] auto recorded(std::filesystem::path const& path, std::string_view version) -> bool;

/// Writes down that @p version is about to use the engine database: one row for each version, the last to use it last.
/// The store is
/// created and migrated as a writer does, and only then.
/// @param path The store's file.
/// @param identity The engine database, as `identity_of` gives it.
/// @param version The Centurion.
/// @return Nothing, or why it could not be written.
export [[nodiscard]] auto record_use(std::filesystem::path const& path, std::string_view identity, std::string_view version)
    -> std::expected<void, error>;

/// Says, writing nothing, why a writer for @p identity would not take the store that is there: one of another engine
/// database, which is said first, as a writer does; one a newer Centurion wrote; or one that cannot be read. A store
/// that is not there, or that names no database, is taken.
/// @param path The file.
/// @param identity The engine database, as `identity_of` gives it.
/// @return Nothing, or `store_mismatch`, `version_skew`, `store_unavailable` or `storage`.
export [[nodiscard]] auto refuses_writer(std::filesystem::path const& path, std::string_view identity)
    -> std::expected<void, error>;

/// Opens the store for writing, creating it when absent at mode 0600 (so its `-wal` and `-shm` files get 0600). With
/// `migration_mode::apply` it migrates the store and then records @p identity when the store has none. With
/// `migration_mode::require` it changes no schema: an absent store or one with a pending migration is
/// `migration_required`. Either way a store that names another identity is `store_mismatch`.
/// @param path The file.
/// @param identity The engine database the caller serves, from `identity_of`.
/// @param mode Whether this caller may migrate the store.
/// @return The connection, or `store_unavailable`, `version_skew`, `migration_failed`, `migration_required` or
///         `store_mismatch`.
export [[nodiscard]] auto open_writer(std::filesystem::path const& path, std::string_view identity,
                                      migration_mode mode = migration_mode::apply) -> std::expected<database, error>;

/// A connection that only reads, and what the open found worth telling.
export struct reader {
  database    connection_; ///< The connection.
  std::string warning_;    ///< Empty, or that the store names another engine database than the one asked for.
};

/// Opens an existing store for reading and changes nothing: it creates no file and applies no migration. It reads
/// `_centurion_migrations` and refuses a store that records a migration this binary does not know or a script it
/// changed (`version_skew`). An older store is read as it is: a table it lacks has nothing recorded. A store that names
/// another engine database than @p identity opens with a warning, since a reader does no harm.
/// @param path The file.
/// @param identity The engine database the caller asks about, from `identity_of`.
/// @return The connection and its warning, empty when the file does not exist, or `store_unavailable` or
///         `version_skew`.
export [[nodiscard]] auto open_reader(std::filesystem::path const& path, std::string_view identity)
    -> std::expected<std::optional<reader>, error>;

/// The most steps in a plan.
export inline constexpr std::size_t max_steps = 12;
/// The most paths one step lists.
export inline constexpr std::size_t max_paths = 16;
/// The most checks one step runs.
export inline constexpr std::size_t max_checks = 4;
/// The most words in one check's argv.
export inline constexpr std::size_t max_argv = 16;

/// One check a plan step runs.
export struct plan_check {
  std::string              name_; ///< One line, 1 to 64 bytes.
  std::vector<std::string> argv_; ///< 1 to 16 words of 1 to 1024 bytes.
};

/// One step of a plan.
export struct plan_step {
  std::string              id_;             ///< 1 to 32 characters of a-z, 0-9, `_` and `-`; unique in the plan.
  std::string              title_;          ///< One line, 1 to 120 bytes.
  std::string              commit_message_; ///< One line, 1 to 100 bytes.
  std::vector<std::string> paths_;          ///< At most 16 relative paths of 1 to 256 bytes.
  std::vector<plan_check>  checks_;         ///< At most 4 checks.
  std::string              instructions_;   ///< 1 to 4000 bytes.
};

/// A plan: what a run is to build, in order.
export struct plan {
  std::string            summary_; ///< 1 to 2000 bytes.
  std::vector<plan_step> steps_;   ///< 1 to 12 steps.
};

/// The most bytes of a plan's canonical serialization.
export inline constexpr std::size_t max_plan_bytes = 49152;

/// Checks a plan against the bounds above: sizes, UTF-8, no control characters, step identifiers unique, and the
/// canonical serialization within `max_plan_bytes`.
/// @param value The plan.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(plan const& value) -> std::expected<void, error>;

/// The canonical serialization of a plan: compact JSON with fixed key order and the steps in position order. The
/// digest is taken over it.
/// @param value The plan.
/// @return The text.
export [[nodiscard]] auto canonical(plan const& value) -> std::string;

/// The SHA-256 of `canonical(value)`, in lowercase hexadecimal.
/// @param value The plan.
/// @return The digest.
export [[nodiscard]] auto digest(plan const& value) -> std::string;

/// What a write of a plan revision did.
export struct put_result {
  std::string sha256_;  ///< The digest of the stored plan.
  bool        created_; ///< `false` when the identical revision was already stored.
};

/// Records revision @p revision of a plan under @p run_id in one transaction. When the revision is absent it is
/// inserted. When it exists with the same digest nothing changes (rows and `recorded_at_ms` stay) and `created_` is
/// false. When it exists with another digest the write is refused as `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The engine's root run identifier, opaque text.
/// @param writer_run_id The identifier of the run that made the write, opaque text.
/// @param revision The revision, from 1.
/// @param value The plan.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_plan(database& target, std::string_view run_id, std::string_view writer_run_id,
                                   std::int64_t revision, plan const& value) -> std::expected<put_result, error>;

/// A plan revision as stored.
export struct stored_plan {
  std::string  run_id_;         ///< The root run it was recorded under.
  std::int64_t revision_;       ///< The revision.
  std::string  writer_run_id_;  ///< The run that wrote it.
  std::string  sha256_;         ///< The digest of the plan.
  std::int64_t recorded_at_ms_; ///< When it was first written, in milliseconds since the epoch.
  plan         content_;        ///< The summary and the steps in position order.
};

/// Reads a plan revision.
/// @param source An open connection to the store.
/// @param run_id The root run identifier.
/// @param revision The revision, or empty for the latest.
/// @return The plan, empty when there is none, or `storage`.
export [[nodiscard]] auto get_plan(database& source, std::string_view run_id, std::optional<std::int64_t> revision)
    -> std::expected<std::optional<stored_plan>, error>;

/// The most bytes of a gate's summary.
export inline constexpr std::size_t max_gate_summary_bytes = 16384;
/// The most bytes of the summary of a gate that shows a publication.
export inline constexpr std::size_t max_publishing_gate_summary_bytes = 32768;
/// The most bytes of the block the host renders for a publication.
export inline constexpr std::size_t max_publication_block_bytes = 30000;
/// The most answers a gate accepts.
export inline constexpr std::size_t max_gate_answers = 8;
/// The most bytes of the reason that comes with a gate answer.
export inline constexpr std::size_t max_reason_bytes = 8192;
/// The most bytes of a steering note.
export inline constexpr std::size_t max_note_bytes = 8192;

/// A gate a workflow opens.
export struct gate {
  std::string              name_;    ///< 1 to 64 characters of a-z, 0-9, `.`, `_` and `-`.
  std::string              summary_; ///< 1 to 16384 bytes of UTF-8, with newlines and tabs allowed.
  std::vector<std::string> answers_; ///< 1 to 8 decisions the gate accepts, each 1 to 32 characters of a-z, 0-9, `_`, `-`.
};

/// Who gave a recorded gate answer, and from where.
export struct answer_origin {
  std::string actor_kind_;  ///< `person` or `workflow`.
  std::string actor_name_;  ///< The actor's name.
  bool        delegated_{}; ///< A delegated actor gave it.
  std::string source_;      ///< `daemon`, `local` or `workflow`; empty for an answer recorded before the store kept it.
};

/// Whether a gate asks for information or for authority.
export enum class gate_kind : std::uint8_t {
  approval, ///< Asks for authority. Every gate that is not marked a question.
  question, ///< Asks for information.
};

/// The first answer of a question gate, which marks it, and the decision recorded for an answer in free text.
export inline constexpr std::string_view question_marker = "answer";

/// The kind of a gate, from the answers it records: a question lists `answer` first and none of `approve`, `reject` and
/// `revise`; its other answers are its choices. Anything else is an approval, so a gate is never taken for a question
/// unless it says so.
/// @param value The gate.
/// @return The kind.
export [[nodiscard]] auto kind_of(gate const& value) -> gate_kind;

/// A gate as stored, with the identity it was written under.
export struct stored_gate {
  std::string  run_id_;       ///< The root run.
  std::string  gate_run_id_;  ///< The run that opened the gate.
  std::string  gate_key_;     ///< The workflow's key for the gate, `phase-N.gate-M`.
  std::string  sha256_;       ///< The digest of the gate.
  std::int64_t opened_at_ms_; ///< When it was first written, in milliseconds since the epoch.
  gate         content_;      ///< The name, summary and answers.
};

/// One attempt to answer a gate.
export struct gate_answer {
  std::string answer_id_;      ///< 1 to 128 bytes; unique among the gate's answers.
  std::string interaction_id_; ///< The engine interaction the answer was given to, 1 to 128 bytes.
  std::string decision_;       ///< One of the gate's answers.
  std::string reason_;         ///< At most 8192 bytes of UTF-8, empty allowed.
  std::string by_principal_;   ///< Who answered, 1 to 128 bytes.
};

/// An answer as stored.
export struct stored_gate_answer {
  std::string  run_id_;         ///< The root run.
  std::string  gate_run_id_;    ///< The run that opened the gate.
  std::string  gate_key_;       ///< The gate's key.
  std::string  sha256_;         ///< The digest of the answer.
  std::int64_t answered_at_ms_; ///< When it was first written.
  gate_answer  content_;        ///< The answer.
};

/// The recorded outcome of a gate.
export struct gate_settlement {
  std::optional<std::string> answer_id_; ///< The answer attempt the engine's answer named, 1 to 128 bytes, or none.
  std::string                decision_;  ///< 1 to 32 characters of a-z, 0-9, `_`, `-`.
};

/// A settlement as stored.
export struct stored_gate_settlement {
  std::string     run_id_;        ///< The root run.
  std::string     gate_run_id_;   ///< The run that opened the gate.
  std::string     gate_key_;      ///< The gate's key.
  std::string     sha256_;        ///< The digest of the settlement.
  std::int64_t    settled_at_ms_; ///< When it was first written.
  gate_settlement content_;       ///< The outcome.
};

/// A steering note.
export struct steering_note {
  std::string note_id_;       ///< The identifier a new note gets, 1 to 128 bytes; ignored when the request already has a note.
  std::string target_run_id_; ///< The run the note is for, 1 to 128 bytes.
  std::string by_principal_;  ///< Who sent it, 1 to 128 bytes.
  std::string request_key_;   ///< The request's idempotency key, 1 to 128 bytes.
  std::string note_;          ///< 1 to 8192 bytes of UTF-8, with newlines and tabs allowed.
};

/// A note as stored.
export struct stored_steering_note {
  std::string   run_id_;     ///< The root run.
  std::string   sha256_;     ///< The digest of the note's content, which leaves out its identifier.
  std::int64_t  sent_at_ms_; ///< When it was first written.
  steering_note content_;    ///< The note, with the identifier it holds.
};

/// Checks a gate: its name, summary and answers.
/// @param value The gate.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(gate const& value) -> std::expected<void, error>;
/// Checks a gate's outcome: its decision and, when there is one, the answer's identifier.
/// @param value The settlement.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(gate_settlement const& value) -> std::expected<void, error>;
/// Checks a gate key: `phase-N.gate-M`, N and M whole numbers of up to 6 digits.
/// @param key The key.
/// @return Success, or `invalid_input`.
export [[nodiscard]] auto validate_gate_key(std::string_view key) -> std::expected<void, error>;
/// The canonical serialization of a gate: compact JSON with fixed key order. The digest is taken over it.
/// @param value The gate.
/// @return The text.
export [[nodiscard]] auto canonical(gate const& value) -> std::string;
/// The SHA-256 of `canonical(value)`, in lowercase hexadecimal.
/// @param value The gate.
/// @return The digest.
export [[nodiscard]] auto digest(gate const& value) -> std::string;
/// The canonical serialization of an answer (all of it, including its identifiers).
/// @param value The answer.
/// @return The text.
export [[nodiscard]] auto canonical(gate_answer const& value) -> std::string;
/// The SHA-256 of `canonical(value)`.
/// @param value The answer.
/// @return The digest.
export [[nodiscard]] auto digest(gate_answer const& value) -> std::string;
/// The canonical serialization of a settlement.
/// @param value The settlement.
/// @return The text.
export [[nodiscard]] auto canonical(gate_settlement const& value) -> std::string;
/// The SHA-256 of `canonical(value)`.
/// @param value The settlement.
/// @return The digest.
export [[nodiscard]] auto digest(gate_settlement const& value) -> std::string;
/// The canonical serialization of a note's content: its target, sender, request key and text, not its identifier.
/// @param value The note.
/// @return The text.
export [[nodiscard]] auto canonical(steering_note const& value) -> std::string;
/// The SHA-256 of `canonical(value)`.
/// @param value The note.
/// @return The digest.
export [[nodiscard]] auto digest(steering_note const& value) -> std::string;

/// Records a gate under (@p run_id, @p gate_run_id, @p gate_key). The same digest again changes nothing; another digest
/// is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param gate_run_id The run that opens the gate.
/// @param gate_key The workflow's key for the gate.
/// @param value The gate.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_gate(database& target, std::string_view run_id, std::string_view gate_run_id,
                                   std::string_view gate_key, gate const& value) -> std::expected<put_result, error>;

/// Records an answer attempt to a recorded gate. The decision must be one of the gate's answers; a gate that is not
/// recorded is `invalid_input`. The same digest under the same `answer_id` changes nothing; another digest is
/// `record_conflict`. Other answers to the same gate are not affected.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @param value The answer.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_gate_answer(database& target, std::string_view run_id, std::string_view gate_run_id,
                                          std::string_view gate_key, gate_answer const& value)
    -> std::expected<put_result, error>;

/// Records the outcome of a recorded gate: written once, and the same digest again changes nothing; another digest is
/// `record_conflict`. A gate that is not recorded is `invalid_input`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @param value The outcome.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_gate_settlement(database& target, std::string_view run_id, std::string_view gate_run_id,
                                              std::string_view gate_key, gate_settlement const& value)
    -> std::expected<put_result, error>;

/// What a write of a steering note did.
export struct note_result {
  std::string note_id_; ///< The identifier of the note the request has: the new one, or the one found.
  std::string sha256_;  ///< The digest of the note's content.
  bool        created_; ///< `false` when the request already had this note.
};

/// Records a note under the root run @p run_id. When the principal's request key already has a note with the same
/// content, nothing changes and the existing identifier comes back; with other content the write is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param value The note, with a candidate identifier.
/// @return The identifier, digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_steering_note(database& target, std::string_view run_id, steering_note const& value)
    -> std::expected<note_result, error>;

/// Who gave a recorded answer of a gate.
/// @param source An open connection.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @param answer_id The answer.
/// @return The actor and the route; none when no action record names the answer.
export [[nodiscard]] auto get_answer_origin(database& source, std::string_view run_id, std::string_view gate_run_id,
                                            std::string_view gate_key, std::string_view answer_id)
    -> std::expected<std::optional<answer_origin>, error>;

/// Reads a gate. A store without the table has nothing recorded.
/// @param source An open connection.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @return The gate, empty when there is none, or `storage`.
export [[nodiscard]] auto get_gate(database& source, std::string_view run_id, std::string_view gate_run_id,
                                   std::string_view gate_key) -> std::expected<std::optional<stored_gate>, error>;
/// Lists the gates of a root run, oldest first.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The gates, or `storage`.
export [[nodiscard]] auto list_gates(database& source, std::string_view run_id) -> std::expected<std::vector<stored_gate>, error>;
/// Reads one answer attempt.
/// @param source An open connection.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @param answer_id The attempt.
/// @return The answer, empty when there is none, or `storage`.
export [[nodiscard]] auto get_gate_answer(database& source, std::string_view run_id, std::string_view gate_run_id,
                                          std::string_view gate_key, std::string_view answer_id)
    -> std::expected<std::optional<stored_gate_answer>, error>;
/// Lists the answer attempts of one gate, oldest first.
/// @param source An open connection.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @return The answers, or `storage`.
export [[nodiscard]] auto list_gate_answers(database& source, std::string_view run_id, std::string_view gate_run_id,
                                            std::string_view gate_key) -> std::expected<std::vector<stored_gate_answer>, error>;
/// Reads the outcome of a gate.
/// @param source An open connection.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @return The settlement, empty when there is none, or `storage`.
export [[nodiscard]] auto get_gate_settlement(database& source, std::string_view run_id, std::string_view gate_run_id,
                                              std::string_view gate_key)
    -> std::expected<std::optional<stored_gate_settlement>, error>;
/// Lists the outcomes of a root run's gates, oldest first.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The settlements, or `storage`.
export [[nodiscard]] auto list_gate_settlements(database& source, std::string_view run_id)
    -> std::expected<std::vector<stored_gate_settlement>, error>;
/// Reads a note by its identifier.
/// @param source An open connection.
/// @param run_id The root run.
/// @param note_id The identifier.
/// @return The note, empty when there is none, or `storage`.
export [[nodiscard]] auto get_steering_note(database& source, std::string_view run_id, std::string_view note_id)
    -> std::expected<std::optional<stored_steering_note>, error>;
/// Lists the notes of a root run, oldest first.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The notes, or `storage`.
export [[nodiscard]] auto list_steering_notes(database& source, std::string_view run_id)
    -> std::expected<std::vector<stored_steering_note>, error>;

/// The most bytes of a snapshot's label.
export inline constexpr std::size_t max_snapshot_label_bytes = 128;
/// The most bytes of the key a snapshot is recorded under.
export inline constexpr std::size_t max_snapshot_key_bytes = 64;
/// The most files a snapshot lists.
export inline constexpr std::size_t max_snapshot_files = 256;
/// The most bytes of one listed path.
export inline constexpr std::size_t max_snapshot_path_bytes = 1024;
/// The most bytes of a snapshot's file list in its canonical (JSON) form.
export inline constexpr std::size_t max_snapshot_files_bytes = 32768;
/// The most bytes of a snapshot's diff.
export inline constexpr std::size_t max_snapshot_diff_bytes = 32768;

/// One file a snapshot lists.
export struct snapshot_file {
  std::string   path_;                  ///< 1 to 1024 bytes of UTF-8.
  char          status_{'M'};           ///< `A`, `M`, `D`, `T`, or `?` for an untracked file.
  std::uint64_t added_{0};              ///< Lines added.
  std::uint64_t removed_{0};            ///< Lines removed.
  bool          path_truncated_{false}; ///< The path was cut at its bound.
  bool          uncommitted_{false};    ///< No commit holds this change yet: it is only in the worktree.
};

/// A snapshot of a run's worktree: what differs from where the worktree began.
export struct workspace_snapshot {
  std::string                label_;            ///< At most 128 bytes of UTF-8 without control characters; empty allowed.
  std::string                base_commit_;      ///< 40 lowercase hex digits.
  std::string                head_;             ///< 40 lowercase hex digits.
  std::vector<snapshot_file> files_;            ///< At most 256 files.
  std::string                diff_;             ///< At most 32768 bytes of UTF-8.
  bool                       truncated_{false}; ///< Whether a bound cut the snapshot.
};

/// A snapshot as stored, with the identity it was written under.
export struct stored_workspace_snapshot {
  std::string        run_id_;         ///< The root run.
  std::string        writer_run_id_;  ///< The run that made the call.
  std::string        call_key_;       ///< The workflow's key for the call.
  std::string        sha256_;         ///< The digest of the snapshot.
  std::int64_t       recorded_at_ms_; ///< When it was first written, in milliseconds since the epoch.
  workspace_snapshot content_;        ///< The snapshot.
};

/// Checks a snapshot: label, commits, files, diff and the bounds of each.
/// @param value The snapshot.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(workspace_snapshot const& value) -> std::expected<void, error>;
/// The canonical serialization of a snapshot: compact JSON with fixed key order. The digest is taken over it.
/// @param value The snapshot.
/// @return The text.
export [[nodiscard]] auto canonical(workspace_snapshot const& value) -> std::string;
/// The SHA-256 of `canonical(value)`, in lowercase hexadecimal.
/// @param value The snapshot.
/// @return The digest.
export [[nodiscard]] auto digest(workspace_snapshot const& value) -> std::string;

/// What a write of a snapshot did.
export struct snapshot_result {
  stored_workspace_snapshot stored_;  ///< The snapshot the key holds: the one just written, or the first one written.
  bool                      created_; ///< `false` when the key already held a snapshot, which is returned unchanged.
};

/// Records a snapshot under (@p run_id, @p writer_run_id, @p call_key) in one transaction. The first write wins: when the
/// key already holds a snapshot, nothing changes and that snapshot comes back, whatever @p value holds.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param writer_run_id The run that made the call.
/// @param call_key The workflow's key for the call, 1 to 64 bytes.
/// @param value The snapshot.
/// @return The stored snapshot and whether this call wrote it, or `invalid_input` or `storage`.
export [[nodiscard]] auto put_workspace_snapshot(database& target, std::string_view run_id, std::string_view writer_run_id,
                                                 std::string_view call_key, workspace_snapshot const& value)
    -> std::expected<snapshot_result, error>;
/// Reads one snapshot. A store without the table has nothing recorded.
/// @param source An open connection.
/// @param run_id The root run.
/// @param writer_run_id The run that made the call.
/// @param call_key The call's key.
/// @return The snapshot, empty when there is none, or `storage`.
export [[nodiscard]] auto get_workspace_snapshot(database& source, std::string_view run_id, std::string_view writer_run_id,
                                                 std::string_view call_key)
    -> std::expected<std::optional<stored_workspace_snapshot>, error>;
/// Lists the snapshots of a root run, oldest first, optionally those of one writer run.
/// @param source An open connection.
/// @param run_id The root run.
/// @param writer_run_id The run that made the calls, or empty for every writer.
/// @return The snapshots, or `storage`.
export [[nodiscard]] auto list_workspace_snapshots(database& source, std::string_view run_id,
                                                   std::optional<std::string_view> writer_run_id)
    -> std::expected<std::vector<stored_workspace_snapshot>, error>;

/// The identity of one Codex call: the root run, the run that made it, its activity and its attempt.
/// Each is 1 to 128 bytes of UTF-8 without control characters.
export struct codex_call_key {
  std::string_view run_id_;        ///< The root run of the tree.
  std::string_view caller_run_id_; ///< The run that made the call.
  std::string_view activity_id_;   ///< The calling activity.
  std::string_view attempt_id_;    ///< The attempt; a retried attempt is another call.
};

/// Records that a Codex call launches, in one transaction. A key already recorded is `record_conflict`: an attempt
/// launches once.
/// @param target A connection from `open_writer`.
/// @param key The call.
/// @return Success, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto begin_codex_call(database& target, codex_call_key const& key) -> std::expected<void, error>;

/// Records the tokens a launched Codex call used and that it ended, in one transaction. A call that reported no usage
/// records 0 for each. Finishing a call twice is `record_conflict`; finishing one never launched is `invalid_input`.
/// @param target A connection from `open_writer`.
/// @param key The call.
/// @param input_tokens Codex's input count, cached input included.
/// @param output_tokens Codex's output count.
/// @return Success, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto finish_codex_call(database& target, codex_call_key const& key, std::uint64_t input_tokens,
                                            std::uint64_t output_tokens) -> std::expected<void, error>;

/// The tokens the finished Codex calls of a root run used: the sum of their input and output counts. Calls still running
/// count nothing. A store without the table has recorded none.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The sum, or `invalid_input` or `storage`.
export [[nodiscard]] auto codex_tokens(database& source, std::string_view run_id) -> std::expected<std::uint64_t, error>;

/// The identity of a running turn: its root run, calling run, activity and attempt, the same four ids as a Codex call's.
export using turn_progress_key = codex_call_key;

/// The most bytes of a running turn's text its row keeps.
export inline constexpr std::size_t max_turn_text_bytes = 4096;
/// The most tool uses a running turn's row lists.
export inline constexpr std::size_t max_turn_tools = 64;
/// The most bytes of a tool use's target.
export inline constexpr std::size_t max_turn_target_bytes = 512;

/// One tool use a running turn asked for, as its progress row shows it.
export struct turn_progress_tool {
  std::string                tool_;   ///< The tool's name, 1 to 64 bytes.
  std::optional<std::string> target_; ///< A path, a pattern or a command's program, at most 512 bytes; never content.
  std::string                status_; ///< `asked`, `ran`, `failed` or `denied`.
};

/// One running model turn, of any vendor, as its progress row shows it.
export struct turn_progress_row {
  std::string   run_id_;              ///< The root run of the tree.
  std::string   caller_run_id_;       ///< The run that made the turn.
  std::string   activity_id_;         ///< The calling activity.
  std::string   attempt_id_;          ///< The attempt.
  std::string   model_;               ///< The model asked for.
  std::uint64_t output_tokens_{};     ///< Output tokens so far, an estimate until final.
  std::string   block_type_;          ///< The block being written: text, thinking, redacted_thinking, tool_use, or empty.
  std::int64_t  started_at_ms_{};     ///< When the row was first written, in Unix milliseconds.
  std::int64_t  last_event_at_ms_{};  ///< When the last event arrived, in Unix milliseconds.
  std::string   vendor_{"anthropic"}; ///< The turn's vendor: `anthropic`, `claude` or `codex`.
  /// The last `max_turn_text_bytes` of the text the model has written, valid UTF-8; thinking text is never kept.
  std::string                     text_{};
  std::vector<turn_progress_tool> tools_{};                ///< The tool uses asked for, in order, at most 64.
  bool                            tools_truncated_{false}; ///< Whether more were asked for than are listed.
  std::optional<std::uint64_t>    input_tokens_{};         ///< Input tokens so far, when reported.
  std::optional<std::uint64_t>    cache_read_tokens_{};    ///< Input tokens read from cache so far, when reported.
  std::optional<std::uint64_t>    cache_write_tokens_{};   ///< Input tokens written to cache so far, when reported.
};

/// Writes a turn's progress row, creating it on the first write and keeping its start time after.
/// @param target A connection from `open_writer`.
/// @param row The row; `started_at_ms_` is ignored once the row exists.
/// @return Success, or `invalid_input` or `storage`.
export [[nodiscard]] auto put_turn_progress(database& target, turn_progress_row const& row) -> std::expected<void, error>;

/// Deletes a turn's progress row when the turn ends; a row that is not there is no error.
/// @param target A connection from `open_writer`.
/// @param key The turn: its root run, calling run, activity and attempt.
/// @return Success, or `invalid_input` or `storage`.
export [[nodiscard]] auto end_turn_progress(database& target, turn_progress_key const& key) -> std::expected<void, error>;

/// The progress rows of a root run's running turns, oldest first. A store without the table has none.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The rows, or `invalid_input` or `storage`.
export [[nodiscard]] auto turn_progress(database& source, std::string_view run_id)
    -> std::expected<std::vector<turn_progress_row>, error>;

/// One finished model turn or agent call, as its `model_calls` row records it. The key is the same four
/// ids as a Codex call's: the root run, the run that made the call, its activity and its attempt.
export struct model_call_row {
  std::string                  run_id_;               ///< The root run of the tree.
  std::string                  caller_run_id_;        ///< The run that made the call.
  std::string                  activity_id_;          ///< The calling activity.
  std::string                  attempt_id_;           ///< The attempt; a retried attempt writes its own row.
  std::string                  kind_;                 ///< `model` for a turn, `agent` for an agent call.
  std::string                  vendor_;               ///< `anthropic`, `claude` or `codex`.
  std::string                  model_;                ///< The model the call used, 1 to 128 bytes.
  std::string                  outcome_;              ///< The call's own outcome, such as `completed`, 1 to 64 bytes.
  std::optional<std::uint64_t> input_tokens_{};       ///< Input tokens, when reported.
  std::optional<std::uint64_t> output_tokens_{};      ///< Output tokens, when reported.
  std::optional<std::uint64_t> cache_read_tokens_{};  ///< Input tokens read from cache, when reported.
  std::optional<std::uint64_t> cache_write_tokens_{}; ///< Input tokens written to cache, when reported.
  std::optional<double>        cost_usd_{};           ///< The cost in US dollars; empty when the call is unpriced.
  /// `cli_reported`, `api_list_price`, `api_unpriced`, `codex_list_price_estimate`, `codex_unpriced` or `subscription`;
  /// `tokens_only` in a row written before Codex calls were priced; empty when no call reached the vendor.
  std::optional<std::string> billing_{};
  std::uint64_t              latency_ms_{}; ///< The call's duration.
  /// `real`; `replay` for a call answered from a recording; `reuse` for a call answered from an earlier run's recorded result.
  std::string  implementation_{"real"};
  std::int64_t ended_at_ms_{}; ///< When the call ended, in Unix milliseconds; 0 means now.
  /// For a `reuse` call, the run whose call answered it, and its calling activity; both are required for it and refused for any
  /// other call.
  std::optional<std::string> source_run_id_{};
  std::optional<std::string> source_activity_id_{}; ///< See `source_run_id_`.
};

/// Records one finished call, in one transaction. A key already recorded is `record_conflict`: an attempt ends once.
/// @param target A connection from `open_writer`.
/// @param row The call.
/// @return Success, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_model_call(database& target, model_call_row const& row) -> std::expected<void, error>;

/// The recorded calls of a root run, oldest first. A store without the table, which is one written before migration 0014,
/// has recorded none.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The rows, or `invalid_input` or `storage`.
export [[nodiscard]] auto model_calls(database& source, std::string_view run_id)
    -> std::expected<std::vector<model_call_row>, error>;

/// What the real calls of one group came to.
export struct model_call_totals {
  std::uint64_t calls_{}; ///< Calls to a vendor.
  /// Calls by outcome, in name order.
  std::map<std::string, std::uint64_t, std::less<>> outcomes_{};
  std::optional<std::uint64_t> input_tokens_{};       ///< The sum of the reported input tokens; empty when none reported any.
  std::optional<std::uint64_t> output_tokens_{};      ///< The sum of the reported output tokens.
  std::optional<std::uint64_t> cache_read_tokens_{};  ///< The sum of the reported cache-read tokens.
  std::optional<std::uint64_t> cache_write_tokens_{}; ///< The sum of the reported cache-write tokens.
  double                       cost_usd_{};           ///< The sum of the priced calls' costs, estimated ones included.
  double                       cost_estimated_usd_{}; ///< The part of `cost_usd_` that is a list-price estimate (Codex).
  std::uint64_t                subscription_calls_{}; ///< Calls billed to a plan, not per token: cost 0, counted apart.
  std::uint64_t                unpriced_calls_{};     ///< Calls with no cost.
  std::optional<std::uint64_t> latency_p50_ms_{};     ///< The median latency (nearest rank); empty with no call.
  std::optional<std::uint64_t> latency_p95_ms_{};     ///< The 95th percentile latency (nearest rank); empty with no call.
  std::uint64_t                replayed_calls_{};     ///< Calls answered from a recording: counted apart, never in the rest.
  std::uint64_t reused_calls_{}; ///< Calls answered from an earlier run's result: counted apart, never in the rest.
};

/// The totals of one vendor and model.
export struct model_call_group : model_call_totals {
  std::string vendor_; ///< The vendor.
  std::string model_;  ///< The model.
};

/// The metrics of a run tree's calls: one group per vendor and model, in that order, and the totals of all.
export struct model_call_metrics {
  std::vector<model_call_group> groups_; ///< By vendor, then model.
  model_call_totals             total_;  ///< Every call together.
};

/// Sums @p rows by vendor and model. A replayed call is only counted, in `replayed_calls_`, and a reused one in `reused_calls_`:
/// neither adds tokens, cost or latency. Latencies are percentiles by nearest rank over the real calls.
/// @param rows The calls of a run tree.
/// @return The groups and the totals.
export [[nodiscard]] auto summarize_model_calls(std::span<model_call_row const> rows) -> model_call_metrics;

/// The models a start chose in place of its script's: by vendor and by the model the script names. A call that names an old
/// model gets that model's replacement, else its vendor's; a call with neither is left as it is.
export struct start_models {
  std::map<std::string, std::string, std::less<>> vendors_{}; ///< Vendor to the model that replaces the call's.
  std::map<std::string, std::string, std::less<>> models_{};  ///< Old model to the model that replaces it.

  /// Whether the start chose no model.
  /// @return True when neither map has an entry.
  [[nodiscard]] auto empty() const noexcept -> bool {
    return vendors_.empty() && models_.empty();
  }
  /// Whether two starts chose the same.
  /// @return True when both maps are equal.
  [[nodiscard]] auto operator==(start_models const&) const -> bool = default;
};

/// What a `delivery start` was asked for beyond the bundle and its input, written before the run starts under the start's
/// principal and request key, which the run's admission also names.
export struct start_choices_row {
  std::string                principal_;       ///< The start's principal, 1 to 128 bytes.
  std::string                request_key_;     ///< The start's request key, 1 to 256 bytes.
  std::optional<std::string> resume_run_id_{}; ///< The run whose calls may answer this run's, when the start asks to resume.
  start_models               models_{};        ///< The models chosen in place of the script's.
  std::int64_t               created_at_ms_{}; ///< Set when the row is written; ignored on input.
};

/// Records a start's choices, in one transaction. The same choices under the same key again change nothing, so a start that is
/// sent twice is one start; other choices under the key are `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param row The choices. Each model is 1 to 128 bytes, and at most 32 are chosen.
/// @return Success, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_start_choices(database& target, start_choices_row const& row) -> std::expected<void, error>;

/// Reads the choices a start recorded. A store written before migration 0016 has none.
/// @param source An open connection.
/// @param principal The start's principal.
/// @param request_key The start's request key.
/// @return The choices, empty when the start recorded none, or `invalid_input` or `storage`.
export [[nodiscard]] auto find_start_choices(database& source, std::string_view principal, std::string_view request_key)
    -> std::expected<std::optional<start_choices_row>, error>;

/// The state of the root run's shared worktree right after one agent call, as a commit in a store of the run's own.
export struct call_state_row {
  std::string root_run_id_;  ///< The root run of the tree.
  std::string run_id_;       ///< The run that made the call.
  std::string activity_id_;  ///< The calling activity.
  std::string base_commit_;  ///< The commit the worktree stands at: 40 lowercase hexadecimal digits.
  std::string state_commit_; ///< The state commit: 40 lowercase hexadecimal digits.
  std::string store_path_;   ///< The bare repository that keeps the state, an absolute path of at most 4096 bytes.
  /// The place of the state among the root run's states: 1 for the first, given as each was recorded or set, never equal for
  /// two states of one root. A state with a higher sequence is the later; the time below can tie.
  std::uint64_t sequence_{};
  std::int64_t  recorded_at_ms_{}; ///< When it was recorded, in Unix milliseconds; 0 means now.
  /// The earlier run whose call answered this one in a resumed run, and that call's activity: both or neither. A state this run
  /// made itself has neither.
  std::optional<std::string> source_run_id_{};
  std::optional<std::string> source_activity_id_{}; ///< See `source_run_id_`.
};

/// Records a call's worktree state. The same state again changes nothing; another under the same key is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param row The state.
/// @return Success, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_call_state(database& target, call_state_row const& row) -> std::expected<void, error>;

/// The recorded states of a root run's calls, in the order of their sequence. A store written before migration 0016 has none.
/// @param source An open connection.
/// @param root_run_id The root run.
/// @return The states, or `invalid_input` or `storage`.
export [[nodiscard]] auto call_states(database& source, std::string_view root_run_id)
    -> std::expected<std::vector<call_state_row>, error>;

/// What a resumed run says about one call.
export struct resume_note_row {
  std::string root_run_id_; ///< The root run of the tree.
  std::string run_id_;      ///< The run that made the call.
  std::string activity_id_; ///< The calling activity.
  std::string kind_;   ///< `miss`: why no earlier call answered it. `mixed_state`: its worktree state may hold a sibling's edits.
  std::string reason_; ///< One fixed word, 1 to 64 bytes.
  std::string detail_; ///< Text for people, at most 512 bytes.
  /// Where a `miss` call stands in its run tree, as the host encodes it, at most 16384 bytes; empty when the note has none. It is
  /// what a run that continues in another process reads to rebuild which calls the first miss ended. `[]` is the place of a miss
  /// whose position could not be read: no call is exempt from it.
  std::string  position_{};
  std::int64_t recorded_at_ms_{}; ///< When it was recorded, in Unix milliseconds; 0 means now.
};

/// Records a note. A note of the same kind for the same call is replaced, except a `miss` that holds a position: the first
/// miss of a call stays, so a call made again at the same place never erases where the prefix ended.
/// @param target A connection from `open_writer`.
/// @param row The note.
/// @return Success, or `invalid_input` or `storage`.
export [[nodiscard]] auto put_resume_note(database& target, resume_note_row const& row) -> std::expected<void, error>;

/// The notes of a root run's calls, oldest first. A store written before migration 0016 has none.
/// @param source An open connection.
/// @param root_run_id The root run.
/// @return The notes, or `invalid_input` or `storage`.
export [[nodiscard]] auto resume_notes(database& source, std::string_view root_run_id)
    -> std::expected<std::vector<resume_note_row>, error>;

/// The most cases of one eval: the engine's ceiling on the children of one run tree.
export inline constexpr std::size_t max_eval_cases = 64;
/// The most checks and scorers together that one case records.
export inline constexpr std::size_t max_eval_scores = 32;
/// The most bytes of a check's or scorer's note, and of a case's.
export inline constexpr std::size_t max_eval_note_bytes = 512;

/// One check's or scorer's outcome for a case: a pass (`kind` `pass`, with `passed_`) or a score (`kind` `score`,
/// with `score_` from 0 to 1 and, when the eval names one, its `threshold_`).
export struct eval_score {
  std::string                name_;        ///< The check's or scorer's name, 1 to 64 bytes.
  std::string                kind_;        ///< `pass` or `score`.
  std::optional<bool>        passed_{};    ///< A pass's outcome.
  std::optional<double>      score_{};     ///< A score, 0 to 1.
  std::optional<double>      threshold_{}; ///< The threshold a score had to meet, 0 to 1.
  bool                       met_{false};  ///< Whether it held: the check, or the score against its threshold.
  std::optional<std::string> note_{};      ///< What the check or scorer said, at most `max_eval_note_bytes`.
};

/// One case of an eval run, as the eval workflow records it.
export struct eval_case {
  std::string                name_;    ///< The case's name, 1 to 128 bytes.
  std::string                verdict_; ///< `pass`, `fail`, `error` or `skipped`.
  std::vector<eval_score>    scores_;  ///< One outcome for each check and scorer that ran, at most `max_eval_scores`.
  std::optional<std::string> note_{};  ///< Why the case is `error` or `skipped`, at most `max_eval_note_bytes`.
  /// The identifier of the case's own run, a child of the root run, 1 to 128 bytes; none for a case whose run never started.
  std::optional<std::string> case_run_id_{};
};

/// A case as stored, with the identity it was written under.
export struct stored_eval_case {
  std::string  run_id_;         ///< The root run.
  std::string  writer_run_id_;  ///< The eval workflow's run.
  std::int64_t position_;       ///< The case's place in the eval, from 1.
  std::string  sha256_;         ///< The digest of the case.
  std::int64_t recorded_at_ms_; ///< When it was first written.
  eval_case    content_;        ///< The case.
};

/// What an eval run came to as a whole.
export struct eval_summary {
  std::string                                     mode_;          ///< `replay` or `live`.
  std::map<std::string, std::string, std::less<>> models_;        ///< The vendor's model that replaced the grant's (`--model`).
  double                                          spent_usd_{};   ///< What the eval's real calls cost.
  std::optional<double>                           ceiling_usd_{}; ///< What this eval was allowed to spend (`--max-usd`).
  std::int64_t                                    cases_{};       ///< The cases of the eval, 0 to `max_eval_cases`.
  std::int64_t                                    passed_{};      ///< Cases with verdict `pass`.
  std::int64_t                                    failed_{};      ///< Cases with verdict `fail`.
  std::int64_t                                    errors_{};      ///< Cases with verdict `error`.
  std::int64_t                                    skipped_{};     ///< Cases with verdict `skipped`.
  std::string                                     eval_sha256_;   ///< The SHA-256 of the eval file.
  std::map<std::string, std::string, std::less<>> case_files_;    ///< Each case file's SHA-256, by name.
  std::optional<std::string> recordings_sha256_{};                ///< The SHA-256 of the recordings file, when there is one.
};

/// A summary as stored, with the identity it was written under.
export struct stored_eval_summary {
  std::string  run_id_;         ///< The root run.
  std::string  writer_run_id_;  ///< The eval workflow's run.
  std::string  sha256_;         ///< The digest of the summary.
  std::int64_t recorded_at_ms_; ///< When it was written.
  eval_summary content_;        ///< The summary.
};

/// Checks a case: name, verdict, scores and notes.
/// @param value The case.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(eval_case const& value) -> std::expected<void, error>;
/// Checks a summary: mode, models, spend, counts (which must add up to the cases) and digests.
/// @param value The summary.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(eval_summary const& value) -> std::expected<void, error>;
/// The canonical serialization of a case, which its digest is over.
/// @param value The case.
/// @return Minified JSON, keys in a fixed order.
export [[nodiscard]] auto canonical(eval_case const& value) -> std::string;
/// The lowercase SHA-256 of `canonical(value)`.
/// @param value The case.
/// @return Sixty-four hex digits.
export [[nodiscard]] auto digest(eval_case const& value) -> std::string;
/// The canonical serialization of a summary, which its digest is over.
/// @param value The summary.
/// @return Minified JSON, keys in a fixed order.
export [[nodiscard]] auto canonical(eval_summary const& value) -> std::string;
/// The lowercase SHA-256 of `canonical(value)`.
/// @param value The summary.
/// @return Sixty-four hex digits.
export [[nodiscard]] auto digest(eval_summary const& value) -> std::string;

/// Records case @p position of an eval run. The same digest again changes nothing; another digest is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param writer_run_id The eval workflow's run.
/// @param position The case's place, 1 to `max_eval_cases`.
/// @param value The case.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_eval_case(database& target, std::string_view run_id, std::string_view writer_run_id,
                                        std::int64_t position, eval_case const& value) -> std::expected<put_result, error>;
/// Records the summary of an eval run. The same digest again changes nothing; another digest is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param writer_run_id The eval workflow's run.
/// @param value The summary.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_eval_summary(database& target, std::string_view run_id, std::string_view writer_run_id,
                                           eval_summary const& value) -> std::expected<put_result, error>;
/// The cases of a root run by position. A store without the table, one written before migration 0015, has none.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The cases, or `invalid_input` or `storage`.
export [[nodiscard]] auto list_eval_cases(database& source, std::string_view run_id)
    -> std::expected<std::vector<stored_eval_case>, error>;
/// The summary of a root run, when it has one. A store without the table has none.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The summary, none when not recorded, or `invalid_input` or `storage`.
export [[nodiscard]] auto get_eval_summary(database& source, std::string_view run_id)
    -> std::expected<std::optional<stored_eval_summary>, error>;

/// The most bytes of a pull request's title.
export inline constexpr std::size_t max_pull_request_title_bytes = 200;
/// The most bytes of a pull request's body.
export inline constexpr std::size_t max_pull_request_body_bytes = 16384;
/// The most bytes of the reason a pull request or a decision gives.
export inline constexpr std::size_t max_delivery_reason_bytes = 2048;
/// The most bytes of a branch name.
export inline constexpr std::size_t max_branch_bytes = 255;
/// The most findings a review or a rework holds.
export inline constexpr std::size_t max_findings = 64;
/// The most acceptance checks a decision records.
export inline constexpr std::size_t max_acceptance_checks = 8;
/// The most build steps a decision records.
export inline constexpr std::size_t max_decision_steps = 64;
/// The most bytes of a decision's canonical serialization.
export inline constexpr std::size_t max_decision_bytes = 98304;
/// The most rounds a delivery request names.
export inline constexpr std::int64_t max_round = 99;

/// The most bytes of a delivery request's prompt.
export inline constexpr std::size_t max_request_prompt_bytes = 40960;
/// The most bytes of a delivery request's specification path.
export inline constexpr std::size_t max_request_path_bytes = 256;
/// The most bytes of the name of a delivery request's shape.
export inline constexpr std::size_t max_request_shape_bytes = 64;
/// The most micro-USD a delivery request's budget names (100 USD).
export inline constexpr std::int64_t max_request_budget_micro_usd = 100'000'000;
/// The most micro-USD a delivery request's per-call ceiling names (20 USD).
export inline constexpr std::int64_t max_request_call_micro_usd = 20'000'000;

/// What a person asked a run to do, and the limits it was started with.
export struct delivery_request {
  std::string              prompt_;                ///< The task, 1 to 40960 bytes of UTF-8, with newlines and tabs allowed.
  std::string              spec_path_;             ///< Where the specification is written, 1 to 256 bytes.
  std::string              branch_;                ///< The branch the work lands on, 1 to 255 bytes.
  std::string              shape_name_;            ///< The name of the specification shape, one line of 1 to 64 bytes.
  std::int64_t             max_rounds_{0};         ///< 1 to 5.
  std::int64_t             fix_rounds_{0};         ///< 0 to 3.
  std::int64_t             max_revisions_{3};      ///< The most spec revisions the spec gate allows, 0 to 8.
  std::int64_t             attempt_budget_{0};     ///< 1 to 4096.
  std::int64_t             budget_micro_usd_{0};   ///< The run's budget in millionths of a US dollar, 1 to 100000000.
  std::int64_t             max_call_micro_usd_{0}; ///< The per-call ceiling in millionths of a dollar, 1 to 20000000.
  std::vector<std::string> lenses_;                ///< The review lenses, 1 to 3 names of 1 to 32 bytes.
  bool                     block_on_major_{false}; ///< Whether a major finding blocks.
};

/// A delivery request as stored.
export struct stored_delivery_request {
  std::string      run_id_;         ///< The root run.
  std::string      writer_run_id_;  ///< The conductor run that wrote it.
  std::string      sha256_;         ///< The digest of the request.
  std::int64_t     recorded_at_ms_; ///< When it was first written.
  delivery_request content_;        ///< The request.
};

/// The pull request text a run presents at its last gate.
export struct pull_request {
  std::string                verdict_; ///< `done` or `escalated`.
  std::string                reason_;  ///< At most 2048 bytes of UTF-8, empty allowed.
  std::string                title_;   ///< One line, 1 to 200 bytes.
  std::string                body_;    ///< 1 to 16384 bytes of UTF-8, with newlines and tabs allowed.
  std::string                branch_;  ///< 1 to 255 bytes.
  std::optional<std::string> head_;    ///< 40 lowercase hex digits, or none when no worktree was ever read.
};

/// A pull request as stored.
export struct stored_pull_request {
  std::string  run_id_;         ///< The root run.
  std::string  writer_run_id_;  ///< The conductor run that wrote it.
  std::string  sha256_;         ///< The digest of the pull request.
  std::int64_t recorded_at_ms_; ///< When it was first written.
  pull_request content_;        ///< The text.
};

/// One finding of a review, or of a rework.
export struct review_finding {
  std::string                 severity_; ///< `blocking`, `major`, `minor` or `nit`.
  std::string                 scope_;    ///< `build` or `plan`.
  std::string                 title_;    ///< One line, 1 to 200 bytes.
  std::string                 detail_;   ///< 1 to 2000 bytes of UTF-8, with newlines and tabs allowed.
  std::optional<std::string>  path_;     ///< A relative path of 1 to 256 bytes.
  std::optional<std::int64_t> line_;     ///< From 1 to 10000000.
  std::optional<std::string>  lens_;     ///< The review lens that raised it, 1 to 32 bytes.
};

/// A round's review: the verdict the review stage gave, or the one the conductor synthesized.
export struct review {
  std::string                 actor_;            ///< The bundle that gave it, `name@version`, 3 to 96 bytes.
  std::string                 summary_;          ///< 1 to 2000 bytes of UTF-8, with newlines and tabs allowed.
  std::vector<std::string>    lenses_;           ///< At most 3 lens names of 1 to 32 bytes.
  bool                        truncated_{false}; ///< Whether a bound cut the diff the reviewers read.
  std::optional<std::int64_t> files_changed_;    ///< How many files the reviewed change touched, when the stage said.
  std::vector<review_finding> findings_;         ///< At most 64, most severe first.
};

/// A review as stored, with the identity it was written under.
export struct stored_review {
  std::string  run_id_;         ///< The root run.
  std::string  writer_run_id_;  ///< The conductor run that wrote it.
  std::int64_t round_;          ///< The round, from 1.
  std::string  sha256_;         ///< The digest of the review.
  std::int64_t recorded_at_ms_; ///< When it was first written.
  review       content_;        ///< The verdict.
};

/// The outcome of one acceptance check.
export struct check_outcome {
  std::string name_;          ///< 1 to 64 bytes.
  bool        passed_{false}; ///< Whether the check passed.
};

/// The outcome of one build step.
export struct step_outcome {
  std::string                id_;            ///< 1 to 64 bytes.
  bool                       passed_{false}; ///< Whether the step passed its checks and review.
  std::optional<std::string> commit_;        ///< The commit the step made, 1 to 64 bytes.
  std::optional<std::string> failure_;       ///< Why the step failed, 1 to 64 bytes.
};

/// The findings a round sent back to the build or the plan.
export struct rework {
  std::string                 summary_;  ///< 1 to 2000 bytes of UTF-8, with newlines and tabs allowed.
  std::vector<review_finding> findings_; ///< 1 to 64.
};

/// A round's decision: what the chain does next and the outcomes it rests on.
export struct decision {
  std::string                action_;      ///< `done`, `rework_build`, `rework_plan` or `escalate`.
  std::string                reason_;      ///< 1 to 2048 bytes of UTF-8, with newlines and tabs allowed.
  std::int64_t               blocking_{0}; ///< How many findings of the round's verdict stop the work, 0 to 64.
  std::vector<check_outcome> acceptance_;  ///< Every acceptance check the round ran, at most 8.
  std::vector<step_outcome>  steps_;       ///< Every build step the round ran, at most 64.
  std::optional<rework>      rework_;      ///< The findings sent back, when the action is a rework.
};

/// A decision as stored, with the identity it was written under.
export struct stored_decision {
  std::string  run_id_;         ///< The root run.
  std::string  writer_run_id_;  ///< The conductor run that wrote it.
  std::int64_t round_;          ///< The round, from 1.
  std::string  sha256_;         ///< The digest of the decision.
  std::int64_t recorded_at_ms_; ///< When it was first written.
  decision     content_;        ///< The decision.
};

/// Checks a pull request: verdict, texts, branch and head.
/// @param value The pull request.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(pull_request const& value) -> std::expected<void, error>;
/// Checks a delivery request: the texts, the limits and the lenses.
/// @param value The request.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(delivery_request const& value) -> std::expected<void, error>;
/// The canonical serialization of a delivery request: compact JSON with fixed key order. The digest is taken over it.
/// @param value The request.
/// @return The text.
export [[nodiscard]] auto canonical(delivery_request const& value) -> std::string;
/// The SHA-256 of `canonical(value)`, in lowercase hexadecimal.
/// @param value The request.
/// @return The digest.
export [[nodiscard]] auto digest(delivery_request const& value) -> std::string;
/// Checks a finding: severity, scope, title, detail, path, line and lens.
/// @param value The finding.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(review_finding const& value) -> std::expected<void, error>;
/// Checks a review: actor, summary, lenses, files changed and every finding.
/// @param value The review.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(review const& value) -> std::expected<void, error>;
/// Checks a decision: action, reason, counts, every outcome, the rework and the size of the canonical serialization.
/// @param value The decision.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(decision const& value) -> std::expected<void, error>;
/// The canonical serialization of a pull request: compact JSON with fixed key order. The digest is taken over it.
/// @param value The pull request.
/// @return The text.
export [[nodiscard]] auto canonical(pull_request const& value) -> std::string;
/// The SHA-256 of `canonical(value)`, in lowercase hexadecimal.
/// @param value The pull request.
/// @return The digest.
export [[nodiscard]] auto digest(pull_request const& value) -> std::string;
/// The canonical serialization of a review, its findings in order.
/// @param value The review.
/// @return The text.
export [[nodiscard]] auto canonical(review const& value) -> std::string;
/// The SHA-256 of `canonical(value)`.
/// @param value The review.
/// @return The digest.
export [[nodiscard]] auto digest(review const& value) -> std::string;
/// The canonical serialization of a decision, its outcomes and rework in order.
/// @param value The decision.
/// @return The text.
export [[nodiscard]] auto canonical(decision const& value) -> std::string;
/// The SHA-256 of `canonical(value)`.
/// @param value The decision.
/// @return The digest.
export [[nodiscard]] auto digest(decision const& value) -> std::string;

/// Records the request of the conductor run @p writer_run_id under the root run @p run_id, one per writer, the first thing
/// the run does. The same digest again changes nothing; another digest is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param writer_run_id The conductor run.
/// @param value The request.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_delivery_request(database& target, std::string_view run_id, std::string_view writer_run_id,
                                               delivery_request const& value) -> std::expected<put_result, error>;
/// Records the pull request of the conductor run @p writer_run_id under the root run @p run_id, one per writer. The same
/// digest again changes nothing; another digest is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param writer_run_id The conductor run.
/// @param value The pull request.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_pull_request(database& target, std::string_view run_id, std::string_view writer_run_id,
                                           pull_request const& value) -> std::expected<put_result, error>;
/// Records the review of round @p round with its findings, in one transaction. The same digest again changes nothing;
/// another digest is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param writer_run_id The conductor run.
/// @param round The round, 1 to 99.
/// @param value The review.
/// @return The digest and whether rows were written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_review(database& target, std::string_view run_id, std::string_view writer_run_id,
                                     std::int64_t round, review const& value) -> std::expected<put_result, error>;
/// Records the decision of round @p round. The same digest again changes nothing; another digest is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param writer_run_id The conductor run.
/// @param round The round, 1 to 99.
/// @param value The decision.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_decision(database& target, std::string_view run_id, std::string_view writer_run_id,
                                       std::int64_t round, decision const& value) -> std::expected<put_result, error>;

/// Lists the delivery requests of a root run, oldest first, optionally those of one writer run. A store without the table
/// has none.
/// @param source An open connection.
/// @param run_id The root run.
/// @param writer_run_id The conductor run, or empty for every writer.
/// @return The requests, or `storage`.
export [[nodiscard]] auto list_delivery_requests(database& source, std::string_view run_id,
                                                 std::optional<std::string_view> writer_run_id)
    -> std::expected<std::vector<stored_delivery_request>, error>;
/// Lists the pull requests of a root run, oldest first, optionally those of one writer run. A store without the table has
/// none.
/// @param source An open connection.
/// @param run_id The root run.
/// @param writer_run_id The conductor run, or empty for every writer.
/// @return The pull requests, or `storage`.
export [[nodiscard]] auto list_pull_requests(database& source, std::string_view run_id,
                                             std::optional<std::string_view> writer_run_id)
    -> std::expected<std::vector<stored_pull_request>, error>;
/// Lists the reviews of a root run by round, optionally those of one writer run or one round.
/// @param source An open connection.
/// @param run_id The root run.
/// @param writer_run_id The conductor run, or empty for every writer.
/// @param round The round, or empty for every round.
/// @return The reviews, or `storage`.
export [[nodiscard]] auto list_reviews(database& source, std::string_view run_id, std::optional<std::string_view> writer_run_id,
                                       std::optional<std::int64_t> round) -> std::expected<std::vector<stored_review>, error>;
/// Lists the decisions of a root run by round, optionally those of one writer run or one round.
/// @param source An open connection.
/// @param run_id The root run.
/// @param writer_run_id The conductor run, or empty for every writer.
/// @param round The round, or empty for every round.
/// @return The decisions, or `storage`.
export [[nodiscard]] auto list_decisions(database& source, std::string_view run_id, std::optional<std::string_view> writer_run_id,
                                         std::optional<std::int64_t> round) -> std::expected<std::vector<stored_decision>, error>;
/// The conductor runs that wrote a pull request, a review or a decision under a root run, in the order they first wrote.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The writer run identifiers, or `storage`.
export [[nodiscard]] auto list_delivery_writers(database& source, std::string_view run_id)
    -> std::expected<std::vector<std::string>, error>;

// ---------------------------------------------------------------------------
// The spec record: versions, comment batches, comments and answers.

/// The most bytes of a spec version's text.
export inline constexpr std::size_t max_spec_bytes = 65536;
/// The most comments in a batch.
export inline constexpr std::size_t max_batch_comments = 64;
/// The most bytes of a batch's canonical form.
export inline constexpr std::size_t max_batch_bytes = 61440;
/// The most bytes of a comment's text.
export inline constexpr std::size_t max_comment_text_bytes = 2048;
/// The most bytes of a comment's quote.
export inline constexpr std::size_t max_quote_bytes = 2048;
/// The most bytes of a comment's replacement.
export inline constexpr std::size_t max_replacement_bytes = 4096;
/// The most bytes of the answer to a comment.
export inline constexpr std::size_t max_answer_bytes = 1024;
/// The most batches one root run holds, orphans from failed sends included.
export inline constexpr std::size_t max_batches_per_root = 64;
/// The largest line number a comment may name.
export inline constexpr std::int64_t max_spec_line = 10'000'000;

/// One comment of a batch.
export struct spec_comment {
  std::string                id_;             ///< 1 to 32 characters of a-z, 0-9, `.`, `_` and `-`; unique in the batch.
  std::string                kind_;           ///< `delete`, `insert`, `replace` or `remark`.
  std::int64_t               first_line_{};   ///< The first line, from 1.
  std::int64_t               last_line_{};    ///< The last line, inclusive, at least the first.
  std::string                quote_;          ///< The text of those lines, at most 2 KiB.
  std::optional<std::string> requirement_id_; ///< 1 to 64 characters of letters, digits, `.`, `_` and `-`.
  std::string                text_;           ///< The comment, at most 2 KiB; empty only for `delete`.
  std::optional<std::string> replacement_;    ///< 1 byte to 4 KiB, present exactly for `insert` and `replace`.
};

/// A comment batch, version 1.
export struct spec_batch {
  std::string               batch_id_;    ///< The SHA-256 of `canonical_without_id`, lowercase hexadecimal.
  std::string               gate_run_id_; ///< The run that opened the gate the batch answers: the conductor, 1 to 128 bytes.
  std::string               gate_key_;    ///< That gate's key in the `gates` table, `phase-N.gate-M`, 1 to 64 bytes.
  std::string               spec_path_;   ///< The spec's path, relative, 1 to 256 bytes.
  std::string               blob_;        ///< The version's git object id, 40 or 64 lowercase hexadecimal digits.
  std::string               actor_kind_;  ///< `person` or `workflow`.
  std::string               by_claimed_;  ///< The claimed principal, one line of 1 to 128 bytes.
  std::vector<spec_comment> comments_;    ///< 1 to 64 comments, in order.
};

/// Checks a batch against the bounds above: the shape and size of every member, the replacement rule by kind, comment
/// identifiers unique, and the canonical form within `max_batch_bytes`. It does not check that `batch_id_` is the digest
/// (see `batch_id`), only that it is empty or 64 lowercase hexadecimal digits.
/// @param value The batch.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(spec_batch const& value) -> std::expected<void, error>;

/// The canonical form of a batch without its `batch_id` member: compact JSON, keys sorted by their bytes, the form the
/// identifier is the digest of.
/// @param value The batch.
/// @return The text.
export [[nodiscard]] auto canonical_without_id(spec_batch const& value) -> std::string;

/// The SHA-256 of `canonical_without_id(value)`, in lowercase hexadecimal.
/// @param value The batch.
/// @return The identifier.
export [[nodiscard]] auto batch_id(spec_batch const& value) -> std::string;

/// The canonical form of a batch with its `batch_id_` member, as it is stored.
/// @param value The batch.
/// @return The text.
export [[nodiscard]] auto canonical(spec_batch const& value) -> std::string;

/// What a write of a comment batch did.
export struct put_batch_result {
  std::string batch_id_; ///< The batch's identifier.
  bool        created_;  ///< `false` when the identical batch was already stored.
};

/// Records a batch under @p run_id for the conductor @p conductor_run_id, with its comments, in one transaction. The
/// content of a batch is its canonical form; `sent_at_ms` is not content. The identifier is recomputed from the batch
/// and must equal `batch_id_`. A batch already stored with the same canonical form for the same conductor is a no-op
/// (`created_` false); the same key with other content, or for another conductor, is `record_conflict`. A root run
/// holds at most `max_batches_per_root` batches. The batch answers a gate: the gate row named by `gate_run_id_` and
/// `gate_key_` must be recorded under @p run_id (`put_gate`), or the batch is `invalid_input`, and the gate must be the
/// conductor's own (`gate_run_id_` equals @p conductor_run_id).
/// @param target A connection from `open_writer`.
/// @param run_id The engine's root run identifier, opaque text.
/// @param conductor_run_id The run that asks the spec gate, opaque text.
/// @param value The batch.
/// @return The identifier and whether rows were written, or `invalid_input`, `record_conflict`, `too_many_batches`,
///         `store_unavailable` or `storage`.
export [[nodiscard]] auto put_spec_batch(database& target, std::string_view run_id, std::string_view conductor_run_id,
                                         spec_batch const& value) -> std::expected<put_batch_result, error>;

/// One answer to a comment.
export struct spec_answer {
  std::string comment_id_; ///< The comment's identifier.
  std::string verdict_;    ///< `applied`, `declined` or `answered`.
  std::string text_;       ///< 1 to 1,024 bytes.
};

/// The answers a version gives to a batch: exactly one for each comment of it.
export struct spec_answered {
  std::string              batch_id_; ///< The batch answered.
  std::vector<spec_answer> answers_;  ///< One for each of its comments.
};

/// A spec version.
export struct spec_version_record {
  std::string  path_;       ///< The spec's path, relative, 1 to 256 bytes.
  std::string  blob_;       ///< The git object id of the bytes, 40 or 64 lowercase hexadecimal digits.
  std::int64_t bytes_{};    ///< The size of `text_` in bytes, at most 64 KiB.
  std::int64_t line_count_; ///< The number of lines of `text_`: a last line without a line feed counts.
  std::string  text_;       ///< The bytes, UTF-8 without a NUL.
};

/// The number of lines of a spec's text: each line feed ends one, and a last line without a line feed counts. This is the
/// count a version records and the library's `spec_lines` reads.
/// @param text The text.
/// @return The count.
export [[nodiscard]] auto count_lines(std::string_view text) noexcept -> std::int64_t;

/// What a write of a spec version did.
export struct put_version_result {
  bool created_; ///< `false` when the identical version was already stored.
};

/// Records revision @p revision of a spec for the conductor @p conductor_run_id under @p run_id and, when @p answered
/// is given, the answers it gives to a batch, in one transaction. The content of a version is its path, blob, bytes,
/// lines, text, the batch it answers and its answers; `recorded_at_ms` is not content. A version already stored with the
/// same content is a no-op (`created_` false); the same key with other content is `record_conflict`. When answers are
/// given the batch must be stored for this conductor and the answers must be exactly one for each of its comments
/// (`invalid_input` otherwise, with nothing written); a batch that another revision has already answered is
/// `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The engine's root run identifier, opaque text.
/// @param conductor_run_id The run that asks the spec gate and writes the versions, opaque text.
/// @param revision The revision, from 1.
/// @param value The version.
/// @param answered The answers this version gives, or empty for a version that answers nothing.
/// @return Whether rows were written, or `invalid_input`, `record_conflict`, `store_unavailable` or `storage`.
export [[nodiscard]] auto put_spec_version(database& target, std::string_view run_id, std::string_view conductor_run_id,
                                           std::int64_t revision, spec_version_record const& value,
                                           std::optional<spec_answered> const& answered)
    -> std::expected<put_version_result, error>;

/// A spec version as stored.
export struct stored_spec_version {
  std::string                run_id_;           ///< The root run it was recorded under.
  std::string                conductor_run_id_; ///< The run that wrote it.
  std::int64_t               revision_{};       ///< The revision.
  spec_version_record        content_;          ///< The path, blob, size, lines and text.
  std::optional<std::string> batch_id_;         ///< The batch this version answers; empty for a first version.
  std::vector<spec_answer>   answers_;          ///< Its answers, in the batch's comment order.
  std::int64_t               recorded_at_ms_{}; ///< When it was first written, in milliseconds since the epoch.
};

/// Reads a spec version.
/// @param source An open connection to the store.
/// @param run_id The root run identifier.
/// @param conductor_run_id The conductor, or empty to take the only one that recorded a version.
/// @param revision The revision, or empty for the latest of the conductor.
/// @return The version, empty when there is none (also when the spec tables do not exist yet), or `ambiguous_conductor`
///         (the message lists the conductors) or `storage`.
export [[nodiscard]] auto get_spec_version(database& source, std::string_view run_id,
                                           std::optional<std::string_view> conductor_run_id, std::optional<std::int64_t> revision)
    -> std::expected<std::optional<stored_spec_version>, error>;

/// A comment batch as stored.
export struct stored_spec_batch {
  std::string  run_id_;           ///< The root run it was recorded under.
  std::string  conductor_run_id_; ///< The conductor it was recorded for.
  spec_batch   content_;          ///< The batch, rebuilt from its rows.
  std::string  canonical_;        ///< The canonical form as stored.
  std::int64_t sent_at_ms_{};     ///< When it was first written, in milliseconds since the epoch.
};

/// Reads a batch of one conductor. The batch is rebuilt from its rows and must equal its stored canonical form, which
/// must hash to the identifier.
/// @param source An open connection to the store.
/// @param run_id The root run identifier.
/// @param conductor_run_id The conductor.
/// @param id The batch's identifier.
/// @return The batch, empty when there is none for this conductor (also when the spec tables do not exist yet), or
///         `storage` when the stored rows are not what a writer made.
export [[nodiscard]] auto get_spec_batch(database& source, std::string_view run_id, std::string_view conductor_run_id,
                                         std::string_view id) -> std::expected<std::optional<stored_spec_batch>, error>;

/// What the store holds for one conductor of a root run.
export struct spec_conductor_record {
  std::string                      conductor_run_id_; ///< The conductor.
  std::vector<stored_spec_version> versions_;         ///< By revision.
  std::vector<stored_spec_batch>   batches_;          ///< By `sent_at_ms`, then identifier.
};

/// Everything the store holds for one root run.
export struct spec_record {
  std::string                        run_id_;     ///< The root run.
  std::vector<spec_conductor_record> conductors_; ///< By conductor run identifier; empty when nothing is recorded.
};

/// Reads every version, batch, comment and answer of a root run.
/// @param source An open connection to the store.
/// @param run_id The root run identifier.
/// @return The record (empty when nothing is recorded, also when the spec tables do not exist yet), or `storage`.
export [[nodiscard]] auto spec_history(database& source, std::string_view run_id) -> std::expected<spec_record, error>;

/// The actions an actor may be granted, in the order readers list them: `comment` (send a batch of
/// comments on a spec version), `ready` (mark a spec version ready), `begin` (answer the spec gate `approve` or `reject`),
/// `gate.answer` (answer every other gate), `steer` (send a steering note), `manage` (add actors, grant and revoke) and `publish`
/// (approve a gate that shows a publication; only a person may hold it).
export inline constexpr std::array<std::string_view, 8> actions{"comment", "ready",  "begin",   "gate.answer",
                                                                "steer",   "manage", "publish", "question.answer"};

/// Whether @p action is one of `actions`.
/// @param action The action's name.
/// @return Whether it is.
export [[nodiscard]] auto valid_action(std::string_view action) -> bool;

/// What an actor is.
export enum class actor_kind : std::uint8_t {
  person,   ///< Mapped from one principal: the scope a socket caller sent in `hello`.
  workflow, ///< Mapped from one bundle name: the calling run's bundle, from the capability call context.
};

/// The kind's name, as stored: `person` or `workflow`.
/// @param kind The kind.
/// @return The name.
export [[nodiscard]] auto to_string(actor_kind kind) -> std::string_view;

/// Reads a kind's name.
/// @param name `person` or `workflow`.
/// @return The kind, or none for another name.
export [[nodiscard]] auto parse_actor_kind(std::string_view name) -> std::optional<actor_kind>;

/// An actor as stored, with its grants. These are Centurion's action grants, about what an actor may do
/// to a run, distinct from the engine's capability grants, which say what a run may do to the world.
export struct actor {
  std::string                actor_id_;        ///< A UUID.
  actor_kind                 kind_{};          ///< Person or workflow.
  std::string                name_;            ///< 1 to 64 characters of `a-z`, `0-9`, `.`, `_` and `-`; unique per kind.
  std::optional<std::string> principal_;       ///< A person's principal; none for a workflow.
  std::optional<std::string> bundle_;          ///< A workflow's bundle name; none for a person.
  std::int64_t               created_at_ms_{}; ///< When it was added, in milliseconds since the epoch.
  std::vector<std::string>   grants_;          ///< The actions it holds, in the order of `actions`.
  /// The principal a delegated actor speaks for; none for the person themselves and for a workflow. A delegated actor
  /// may hold `question.answer` only, and reaches that person's runs.
  std::optional<std::string> acts_for_{};

  /// Whether the actor holds @p action.
  /// @param action The action.
  /// @return Whether it does.
  [[nodiscard]] auto holds(std::string_view action) const -> bool;
};

/// Checks an actor's name: 1 to 64 characters of `a-z`, `0-9`, `.`, `_` and `-`.
/// @param name The name.
/// @return Success, or `invalid_input`.
export [[nodiscard]] auto validate_actor_name(std::string_view name) -> std::expected<void, error>;

/// Adds an actor with no grants. Adding the same actor again (same kind, name and principal or bundle) changes nothing and
/// returns the one stored, so a retried request settles once.
/// @param target An open connection to the store.
/// @param kind Person or workflow.
/// @param name The actor's name.
/// @param mapped_from A person's principal (a valid scope, 1 to 64 characters) or a workflow's bundle name (1 to 128 bytes).
/// @param acts_for For a delegated actor, the principal of the person it acts for: a person who acts for nobody, and not
///        the actor's own.
/// @return The actor and whether this call added it; `invalid_input`; or `record_conflict` when the name of that kind, the
///         principal or the bundle already belongs to another actor.
export [[nodiscard]] auto add_actor(database& target, actor_kind kind, std::string_view name, std::string_view mapped_from,
                                    std::optional<std::string_view> acts_for = std::nullopt)
    -> std::expected<std::pair<actor, bool>, error>;

/// Lists every actor with its grants, by kind (persons first) and then by name.
/// @param source An open connection to the store.
/// @return The actors (none when the store predates migration `0009_actors_and_grants`), or `storage`.
export [[nodiscard]] auto list_actors(database& source) -> std::expected<std::vector<actor>, error>;

/// Finds an actor by kind and name.
/// @param source An open connection to the store.
/// @param kind Person or workflow.
/// @param name The name.
/// @return The actor, none when there is no such actor, or `storage`.
export [[nodiscard]] auto find_actor(database& source, actor_kind kind, std::string_view name)
    -> std::expected<std::optional<actor>, error>;

/// Finds the person a principal maps to. Never a fallback: a principal with no person row has no actor.
/// @param source An open connection to the store.
/// @param principal The caller's principal.
/// @return The person, none when the principal maps to no actor, or `storage`.
export [[nodiscard]] auto actor_for_principal(database& source, std::string_view principal)
    -> std::expected<std::optional<actor>, error>;

/// Finds the workflow a bundle name maps to.
/// @param source An open connection to the store.
/// @param bundle The calling run's bundle name, from the capability call context.
/// @return The workflow, none when the bundle maps to no actor, or `storage`.
export [[nodiscard]] auto actor_for_bundle(database& source, std::string_view bundle)
    -> std::expected<std::optional<actor>, error>;

/// Resolves the person @p principal maps to and checks that it holds @p action: the check every action on a run takes
/// before it writes anything.
/// @param source An open connection to the store.
/// @param principal The caller's principal.
/// @param action One of `actions`.
/// @return The person; `actor_not_found` when the principal maps to no actor; `not_granted` when the person does not hold
///         @p action; `invalid_input` for an unknown action; or `storage`.
export [[nodiscard]] auto authorize_person(database& source, std::string_view principal, std::string_view action)
    -> std::expected<actor, error>;

/// Grants actions to an actor, recording who granted them. An action it already holds keeps its first record.
/// @param target An open connection to the store.
/// @param actor_id The actor.
/// @param granted The actions, each one of `actions`.
/// @param by_actor_id The person granting them.
/// @return The actions this call added, in the order of `actions`; `invalid_input` for an unknown action or none;
///         `actor_not_found` for an unknown actor; or `storage`.
export [[nodiscard]] auto grant_actions(database& target, std::string_view actor_id, std::span<std::string const> granted,
                                        std::string_view by_actor_id) -> std::expected<std::vector<std::string>, error>;

/// Revokes actions from an actor. Revoking `manage` from the last person who holds it is refused, so the store always has a
/// person who can manage actors.
/// @param target An open connection to the store.
/// @param actor_id The actor.
/// @param revoked The actions, each one of `actions`.
/// @return The actions this call removed, in the order of `actions`; `invalid_input` for an unknown action, for none, or
///         for the last `manage`; `actor_not_found` for an unknown actor; or `storage`.
export [[nodiscard]] auto revoke_actions(database& target, std::string_view actor_id, std::span<std::string const> revoked)
    -> std::expected<std::vector<std::string>, error>;

/// The state of an action record.
export enum class action_state : std::uint8_t {
  pending,   ///< Written; the engine call that carries the row's ids has not returned.
  delivered, ///< The engine call went through (or replayed one that did).
  failed,    ///< The engine refused the call; `error` holds its code.
  recorded,  ///< A row that reaches no run: a loop write, or a verdict on a superseded version.
};

/// The state's name, as stored.
/// @param state The state.
/// @return `pending`, `delivered`, `failed` or `recorded`.
export [[nodiscard]] auto to_string(action_state state) -> std::string_view;

/// The kinds of row an action record describes.
export inline constexpr std::array<std::string_view, 5> action_records{"gate_answer", "steering_note", "spec_batch", "spec_ready",
                                                                       "spec_version"};

/// Who acts and under which grant, as a write operation records it beside the row it writes.
export struct action_attempt {
  std::string                actor_id_;    ///< The resolved actor.
  std::string                action_;      ///< The grant the operation checked, or `revise_loop` for the conductor's writes.
  std::optional<std::string> principal_;   ///< The caller's principal, for a person; none for a workflow.
  std::optional<std::string> request_key_; ///< The operation's request key, 1 to 128 bytes, when it has one.
  std::optional<std::string> source_{};    ///< How it came: `daemon`, `local` or `workflow`; none for the conductor's writes.
};

/// An action record as stored.
export struct action_record {
  std::string                run_id_;      ///< The root run.
  std::string                record_;      ///< One of `action_records`.
  std::string                record_key_;  ///< The row's key within the root run.
  std::string                actor_id_;    ///< Who acted.
  std::string                action_;      ///< Under which grant.
  std::optional<std::string> principal_;   ///< The caller's principal, for a person.
  std::optional<std::string> request_key_; ///< The operation's request key.
  action_state               state_{};     ///< Whether the action reached the run.
  std::optional<std::string> error_;       ///< The engine's code, when `failed`.
  std::int64_t               acted_at_ms_; ///< When the record was first written.
};

/// The key of a gate answer's action record within its root run: `<gate run>/<gate key>/<answer id>`.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @param answer_id The answer attempt.
/// @return The key.
export [[nodiscard]] auto gate_answer_record_key(std::string_view gate_run_id, std::string_view gate_key,
                                                 std::string_view answer_id) -> std::string;

/// Records an answer attempt as `put_gate_answer` does and, in the same transaction, its action record in state `pending`,
/// keyed `gate_answer_record_key`. A retry that finds the same answer writes no answer and adds the
/// record if it is missing; a record that names another actor or action is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @param value The answer.
/// @param acted Who answers, under which grant.
/// @return The digest and whether an answer row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_gate_answer(database& target, std::string_view run_id, std::string_view gate_run_id,
                                          std::string_view gate_key, gate_answer const& value, action_attempt const& acted)
    -> std::expected<put_result, error>;

/// Records a steering note as `put_steering_note` does and, in the same transaction, its action record in state `pending`,
/// keyed by the note's identifier. A retry that finds the request's note adds the record if it is missing.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param value The note, with a candidate identifier.
/// @param acted Who steers, under which grant.
/// @return The identifier, digest and whether a note was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_steering_note(database& target, std::string_view run_id, steering_note const& value,
                                            action_attempt const& acted) -> std::expected<note_result, error>;

/// Sets an action record's state once the engine call returned: `delivered`, or `failed` with the engine's code.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param record The kind of row, one of `action_records`.
/// @param record_key The row's key.
/// @param state The new state.
/// @param failure The engine's code for `failed`, 1 to 64 bytes; none otherwise.
/// @return Success; `invalid_input` when no such record exists or the arguments break their bounds; or `storage`.
export [[nodiscard]] auto set_action_state(database& target, std::string_view run_id, std::string_view record,
                                           std::string_view record_key, action_state state,
                                           std::optional<std::string_view> failure = std::nullopt) -> std::expected<void, error>;

/// Reads one action record.
/// @param source An open connection.
/// @param run_id The root run.
/// @param record The kind of row.
/// @param record_key The row's key.
/// @return The record, none when there is none (or the store predates migration `0010_action_records`), or `storage`.
export [[nodiscard]] auto get_action_record(database& source, std::string_view run_id, std::string_view record,
                                            std::string_view record_key) -> std::expected<std::optional<action_record>, error>;

/// Finds the action record a principal's request wrote for one kind of row: how a retry whose row can no longer be
/// addressed (its gate is no longer pending) finds the record to settle.
/// @param source An open connection.
/// @param principal The caller's principal.
/// @param record The kind of row.
/// @param request_key The request key.
/// @return The record, none when the request wrote none, or `storage`.
export [[nodiscard]] auto find_action_by_request(database& source, std::string_view principal, std::string_view record,
                                                 std::string_view request_key)
    -> std::expected<std::optional<action_record>, error>;

/// Finds the action record an actor's request wrote for one kind of row: the lookup `find_action_by_request` makes for a
/// person, for a workflow, whose records carry no principal.
/// @param source An open connection.
/// @param actor_id The actor.
/// @param record The kind of row.
/// @param request_key The request key.
/// @return The record, none when the request wrote none, or `storage`.
export [[nodiscard]] auto find_action_by_actor_request(database& source, std::string_view actor_id, std::string_view record,
                                                       std::string_view request_key)
    -> std::expected<std::optional<action_record>, error>;

/// Records what `centurion.spec.send` writes, in one transaction: the batch as `put_spec_batch` does, its
/// `revise` answer attempt as `put_gate_answer` does (the gate is the batch's), and the batch's action record (`spec_batch`,
/// keyed by the batch's identifier) in state `pending`. A retry that finds the same batch and answer writes no rows and adds the
/// record if it is missing.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param conductor_run_id The run that asks the spec gate.
/// @param batch The batch.
/// @param answer The `revise` answer attempt to the batch's gate.
/// @param acted Who sends it, under `comment`.
/// @return The batch's identifier and whether the batch was written; or `invalid_input`, `record_conflict`,
///         `too_many_batches` or `storage`, with nothing written.
export [[nodiscard]] auto put_spec_send(database& target, std::string_view run_id, std::string_view conductor_run_id,
                                        spec_batch const& batch, gate_answer const& answer, action_attempt const& acted)
    -> std::expected<put_batch_result, error>;

/// The key of a spec version's action record within its root run: `<conductor run>/<revision>`.
/// @param conductor_run_id The conductor.
/// @param revision The revision.
/// @return The key.
export [[nodiscard]] auto spec_version_record_key(std::string_view conductor_run_id, std::int64_t revision) -> std::string;

/// Records a spec version as `put_spec_version` does and, in the same transaction, the action record that names who wrote it:
/// `spec_version`, keyed `spec_version_record_key`, in state `recorded`. The revision loop's answers are
/// part of the version, so this record names their actor too.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param conductor_run_id The conductor.
/// @param revision The revision.
/// @param value The version.
/// @param answered The answers it gives, or none.
/// @param acted The conductor's workflow actor, under `revise_loop`.
/// @return As `put_spec_version`.
export [[nodiscard]] auto put_spec_version(database& target, std::string_view run_id, std::string_view conductor_run_id,
                                           std::int64_t revision, spec_version_record const& value,
                                           std::optional<spec_answered> const& answered, action_attempt const& acted)
    -> std::expected<put_version_result, error>;

/// A ready verdict on one spec version of a conductor.
export struct spec_ready_verdict {
  std::string  verdict_id_;       ///< The verdict, 1 to 128 bytes.
  std::string  conductor_run_id_; ///< The conductor whose version it is.
  std::int64_t revision_{};       ///< The version's revision.
  std::string  blob_;             ///< The version's blob.
};

/// A ready verdict as stored, with its actor and whether it reached the run.
export struct stored_spec_ready {
  std::string                 run_id_;           ///< The root run.
  spec_ready_verdict          content_;          ///< The verdict.
  std::string                 actor_id_;         ///< Who marked the version ready.
  std::string                 actor_name_;       ///< That actor's name.
  actor_kind                  actor_kind_{};     ///< That actor's kind.
  std::int64_t                recorded_at_ms_{}; ///< When it was written.
  std::optional<action_state> state_;            ///< Its action record's state: only `delivered` counts.
  std::optional<std::string>  error_;            ///< The engine's code, when `failed`.
};

/// What a write of a ready verdict did.
export struct put_ready_result {
  bool created_; ///< `false` when the identical verdict was already stored.
};

/// Records a ready verdict and its action record (`spec_ready`, keyed by the verdict) in one transaction.
/// The verdict must name a version the conductor recorded under @p run_id. The same verdict again writes nothing and adds the
/// record if it is missing; other content under its identifier is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param value The verdict.
/// @param acted Who marks it ready, under `ready`.
/// @param initial `pending` when the verdict is signalled to the run, `recorded` for a superseded version.
/// @return Whether the verdict was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_spec_ready(database& target, std::string_view run_id, spec_ready_verdict const& value,
                                         action_attempt const& acted, action_state initial)
    -> std::expected<put_ready_result, error>;

/// Lists the ready verdicts of a root run, oldest first.
/// @param source An open connection.
/// @param run_id The root run.
/// @return The verdicts (none when the store predates migration `0010_action_records`), or `storage`.
export [[nodiscard]] auto list_spec_ready(database& source, std::string_view run_id)
    -> std::expected<std::vector<stored_spec_ready>, error>;

/// The first ready verdict on a version that reached the run (its action record is `delivered`): while one stands, the version
/// takes no more comments.
/// @param source An open connection.
/// @param run_id The root run.
/// @param conductor_run_id The conductor.
/// @param blob The version's blob.
/// @return The verdict, none when no delivered verdict names the version, or `storage`.
export [[nodiscard]] auto ready_for_version(database& source, std::string_view run_id, std::string_view conductor_run_id,
                                            std::string_view blob) -> std::expected<std::optional<stored_spec_ready>, error>;

/// What a workflow asks to publish: a branch of a repository at one head commit, with the text of its pull request, and the block
/// of text the host rendered from them for a gate.
export struct publication {
  std::string  publication_id_; ///< The SHA-256 of the root run, the step key and the content: 64 lowercase hex digits.
  std::string  step_key_;   ///< The workflow's key for the step, 1 to 160 characters of `A-Z`, `a-z`, `0-9`, `.`, `_`, `/`, `-`.
  std::string  owner_;      ///< The GitHub owner of the remote.
  std::string  repo_;       ///< The GitHub repository's name.
  std::string  base_;       ///< The base branch the pull request is against.
  std::string  merge_base_; ///< The commit the branch's commits are counted from.
  std::string  branch_;     ///< The branch to push.
  std::string  head_;       ///< The commit the branch holds and that is pushed.
  std::int64_t commit_count_{}; ///< The commits since the merge base, 1 to 64.
  std::string  title_;          ///< One line, 1 to 256 bytes.
  std::string  body_;           ///< At most 16 KiB.
  std::string  block_;          ///< The text the host rendered; at most `max_publication_block_bytes`.
};

/// A publication as stored.
export struct stored_publication {
  std::string  run_id_;        ///< The root run.
  std::int64_t created_at_ms_; ///< When it was first written.
  publication  content_;       ///< The publication.
};

/// The pull request a publication opened or adopted.
export struct publication_result {
  std::int64_t pr_number_{}; ///< The pull request's number.
  std::string  node_id_;     ///< Its GraphQL node id.
  std::string  url_;         ///< Its address.
  std::string  head_;        ///< The commit it was opened from.
  std::string  branch_;      ///< The branch it was opened from.
  std::string  outcome_;     ///< `opened`, or `adopted` for one that was already there.
};

/// Checks a publication: the identifiers and the bounds of every text.
/// @param value The publication.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(publication const& value) -> std::expected<void, error>;

/// Records a publication under the root run @p run_id. The same publication again changes nothing; other content under the same
/// identifier is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param value The publication.
/// @return Whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_publication(database& target, std::string_view run_id, publication const& value)
    -> std::expected<put_result, error>;

/// Reads a publication.
/// @param source An open connection.
/// @param run_id The root run.
/// @param publication_id The publication's identifier.
/// @return The publication, none when there is none, or `storage`.
export [[nodiscard]] auto get_publication(database& source, std::string_view run_id, std::string_view publication_id)
    -> std::expected<std::optional<stored_publication>, error>;

/// Records a gate that shows a publication, as `put_gate` does, and in the same transaction the link from the gate to the
/// publication. The publication must be recorded under @p run_id and the gate's summary must hold its block byte for byte
/// (`publication_not_shown` otherwise); the summary may then be up to `max_publishing_gate_summary_bytes`. The same gate and link
/// again change nothing; the same gate with another link, or with none, is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param gate_run_id The run that opens the gate.
/// @param gate_key The workflow's key for the gate.
/// @param value The gate.
/// @param publication_id The publication the gate shows.
/// @return The digest and whether a row was written, or `invalid_input`, `publication_not_shown`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_gate(database& target, std::string_view run_id, std::string_view gate_run_id,
                                   std::string_view gate_key, gate const& value, std::string_view publication_id)
    -> std::expected<put_result, error>;

/// The publication a gate shows.
/// @param source An open connection.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @return The publication's identifier, none when the gate shows none (or the store predates migration
///         `0019_publications`), or `storage`.
export [[nodiscard]] auto get_gate_publication(database& source, std::string_view run_id, std::string_view gate_run_id,
                                               std::string_view gate_key) -> std::expected<std::optional<std::string>, error>;

/// Records the pull request a publication opened. The same result again changes nothing; another result is `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The root run.
/// @param publication_id The publication.
/// @param value The result.
/// @return Whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_publication_result(database& target, std::string_view run_id, std::string_view publication_id,
                                                 publication_result const& value) -> std::expected<put_result, error>;

/// Reads the pull request a publication opened.
/// @param source An open connection.
/// @param run_id The root run.
/// @param publication_id The publication.
/// @return The result, none when there is none, or `storage`.
export [[nodiscard]] auto get_publication_result(database& source, std::string_view run_id, std::string_view publication_id)
    -> std::expected<std::optional<publication_result>, error>;

/// What the store says of a request to publish.
export enum class approval : std::uint8_t {
  approved,            ///< A person approved the gate that shows this publication, under the action `publish`.
  publication_unknown, ///< The root run holds no such publication.
  gate_unknown,        ///< The calling run opened no such gate.
  gate_shows_another,  ///< The gate shows another publication, or none.
  not_settled,         ///< The gate has no outcome yet.
  not_approved,        ///< The outcome is not an approval by a person under `publish` whose action reached the run.
};

/// Reads whether the gate @p gate_key of the run @p gate_run_id, in the root run @p run_id, was approved for the publication
/// @p publication_id: the publication exists, the gate shows it, the gate's outcome is `approve` and names an answer whose
/// decision is `approve` and whose action record is `delivered` or still `pending` (never `failed` or `recorded`), under the
/// action `publish`, by an actor that is a person.
/// @param source An open connection.
/// @param run_id The root run.
/// @param gate_run_id The run that opened the gate.
/// @param gate_key The gate's key.
/// @param publication_id The publication.
/// @return What the store says, or `storage`.
export [[nodiscard]] auto publication_approval(database& source, std::string_view run_id, std::string_view gate_run_id,
                                               std::string_view gate_key, std::string_view publication_id)
    -> std::expected<approval, error>;

namespace detail {
/// The embedded scripts, defined in a generated unit.
/// @return The scripts.
[[nodiscard]] auto embedded_migration_files() -> std::span<engine::store::sqlite::migration_file const>;
} // namespace detail

} // namespace centurion::store
