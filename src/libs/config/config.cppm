/// @file
/// @brief Centurion's home directory and its `config.toml`, which is read and changed in place.
///
/// The home is `$CENTURION_HOME` when it is set and not empty, else `~/.centurion`. Its `config.toml`, which an install
/// writes once, is read with a reader for the subset an install uses: `[table]` headers, `key = value` lines with a basic
/// string, an integer or a boolean, comments and blank lines. Anything else is an error that names the file and the line.
/// Unknown tables and keys are not errors, so an install can add settings for other programs. A missing file is an empty one.
export module centurion.config;

import std;

namespace centurion::config {

/// The file in the home that holds the settings.
export inline constexpr std::string_view file_name = "config.toml";

/// The kind of a value the reader understands.
export enum class value_kind : std::uint8_t {
  string,  ///< A basic string, `"..."`.
  integer, ///< A decimal integer with an optional sign.
  decimal, ///< A decimal number with a fractional part, such as `0.075`, and an optional sign. No exponent.
  boolean, ///< `true` or `false`.
};

/// One value, with the line it was written on.
export struct value {
  value_kind   kind_{value_kind::string}; ///< Which member below holds the value.
  std::string  string_;                   ///< The decoded string when `kind_` is `string`.
  std::int64_t integer_{0};               ///< The number when `kind_` is `integer`.
  double       decimal_{0.0};             ///< The number when `kind_` is `decimal`.
  bool         boolean_{false};           ///< The flag when `kind_` is `boolean`.
  std::size_t  line_{0};                  ///< The 1-based line of the value.
  std::size_t  column_{0};                ///< The byte in that line where the value is written, from 0.
  std::size_t  size_{0};                  ///< How many bytes the written value takes, quotes included.
};

/// The settings of one `config.toml`: tables of keys. Keys written before any table header belong to the table `""`.
export class document {
  std::map<std::string, std::map<std::string, value, std::less<>>, std::less<>> _tables;
  std::map<std::string, std::size_t, std::less<>>                               _headers;

public:
  /// Adds a value. @return false when the key is already in the table.
  /// @param table The table's name.
  /// @param key The key.
  /// @param entry The value.
  auto add(std::string_view table, std::string_view key, value entry) -> bool;

  /// Records a table header. @return false when the table is already there.
  /// @param table The table's name.
  /// @param line The 1-based line of the header.
  auto declare(std::string_view table, std::size_t line = 0) -> bool;

  /// The line of a table's header.
  /// @param table The table's name.
  /// @return The 1-based line, or 0 when no header names the table.
  [[nodiscard]] auto header_line(std::string_view table) const -> std::size_t;

  /// Whether the table is there: its header was written, or a key was added to it.
  /// @param table The table's name.
  /// @return Whether it is.
  [[nodiscard]] auto declared(std::string_view table) const -> bool;

  /// The keys of a table, in order.
  /// @param table The table's name.
  /// @return The keys; none when the table is absent.
  [[nodiscard]] auto keys(std::string_view table) const -> std::vector<std::string>;

  /// The names of the tables written as `[parent."name"]`, in order.
  /// @param parent The table's bare name.
  /// @return The decoded names.
  [[nodiscard]] auto names_under(std::string_view parent) const -> std::vector<std::string>;

  /// Finds one value of a table written as `[parent."name"]`.
  /// @param parent The table's bare name.
  /// @param name The decoded name.
  /// @param key The key.
  /// @return The value, or null when the table or the key is absent.
  [[nodiscard]] auto find_under(std::string_view parent, std::string_view name, std::string_view key) const -> value const*;

  /// Finds one value.
  /// @param table The table's name.
  /// @param key The key.
  /// @return The value, or null when the table or the key is absent.
  [[nodiscard]] auto find(std::string_view table, std::string_view key) const -> value const*;
};

/// Reads the text of a `config.toml`.
/// @param text The file's content.
/// @param name The name to put before the line number in an error, usually the file's path.
/// @return The settings, or `<name>:<line>: <what is not supported or wrong>`.
export [[nodiscard]] auto parse(std::string_view text, std::string_view name) -> std::expected<document, std::string>;

/// Reads a `config.toml` from disk.
/// @param path The file.
/// @return The settings; an empty document when the file does not exist; or an error that names the file (and the line).
export [[nodiscard]] auto read(std::filesystem::path const& path) -> std::expected<document, std::string>;

/// The table a change is made in: `[bare]`, or `[bare."quoted"]` for one named by a string.
export struct table_name {
  std::string                bare_;     ///< Letters, digits, `_` and `-`.
  std::optional<std::string> quoted_{}; ///< The quoted part, never empty; none when the table has none.
};

/// What a change does.
export enum class change_kind : std::uint8_t {
  set,          ///< Gives a key a value: replaces the value, adds the line, or appends the table.
  unset,        ///< Removes the line of a key. A key that is not there is no change.
  remove_table, ///< Removes a table's header and its keys. Comment lines stay. An absent table is no change.
};

/// A value to write.
export using new_value = std::variant<std::string, std::int64_t, bool>;

/// One change to a `config.toml`.
export struct change {
  change_kind kind_{change_kind::set}; ///< What to do.
  table_name  table_;                  ///< Where.
  std::string key_{};                  ///< The key; not read by `remove_table`.
  new_value   value_{};                ///< The value; read by `set` only.
};

/// Chooses the changes from what the file holds now. An error leaves the file as it is and is passed on.
export using decide_changes = std::function<std::expected<std::vector<change>, std::string>(document const&)>;

/// Is told, in one sentence, that an edit is still waiting for another writer.
export using report_wait = std::function<void(std::string_view message)>;

/// How an edit ended.
export enum class edit_result : std::uint8_t {
  unchanged, ///< Nothing differed; the file was not written.
  written,   ///< The file holds the changes.
};

/// Changes a `config.toml` in place.
///
/// The edit holds an exclusive `flock` on the file's folder, the folder of the file a link leads to, from before it reads
/// until the new file is in place, so of two writers the second reads what the first wrote. Every byte a change does not
/// name stays: comments, order, unknown tables, line endings and a missing last newline. The new file is written beside
/// the old one and renamed over it, with the old one's mode, owner, group and, on macOS, access list; a new file is for
/// its owner alone. A file the reader does not accept, a read-only file, a link that leads nowhere, an empty quoted name
/// and an owner that cannot be kept are refused, and the file stays as it was.
///
/// A program that takes no lock may save the file meanwhile. Just before the new file takes its place, the file, the
/// link and the folder are compared with what was read; when something moved, the edit reads again and asks again, a few
/// times, and then gives up with nothing changed. A save between that comparison and the rename is still lost. A file
/// that was not there is put in place with a call that fails when one has appeared.
///
/// Nobody is asked about anything here: a caller whose change widens what a run may do asks a person first.
/// @param path The file. It and its folder are made when a change needs them.
/// @param decide Chooses the changes under the lock, from what the file holds then. It must not edit the same folder.
/// When the folder is not there yet, it is also asked before the folder is made, and it is asked again when the file
/// changed under it.
/// @param waiting Told once when the lock is not free after about a second.
/// @param limit How long to wait for the lock before giving up with nothing changed.
/// @return How it ended, or what stopped it, which names the file.
export [[nodiscard]] auto edit(std::filesystem::path const& path, decide_changes const& decide, report_wait const& waiting,
                               std::chrono::milliseconds limit) -> std::expected<edit_result, std::string>;

/// Centurion's home directory: `$CENTURION_HOME` when it is set and not empty, else `~/.centurion`, as an absolute path.
/// @return The home. It is not created.
export [[nodiscard]] auto home() -> std::filesystem::path;

} // namespace centurion::config
