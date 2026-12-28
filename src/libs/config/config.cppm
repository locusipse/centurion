/// @file
/// @brief Centurion's home directory and its `config.toml`.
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
};

/// The settings of one `config.toml`: tables of keys. Keys written before any table header belong to the table `""`.
export class document {
  std::map<std::string, std::map<std::string, value, std::less<>>, std::less<>> _tables;

public:
  /// Adds a value. @return false when the key is already in the table.
  /// @param table The table's name.
  /// @param key The key.
  /// @param entry The value.
  auto add(std::string_view table, std::string_view key, value entry) -> bool;

  /// Records a table header. @return false when the table is already there.
  /// @param table The table's name.
  auto declare(std::string_view table) -> bool;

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

/// Centurion's home directory: `$CENTURION_HOME` when it is set and not empty, else `~/.centurion`, as an absolute path.
/// @return The home. It is not created.
export [[nodiscard]] auto home() -> std::filesystem::path;

} // namespace centurion::config
