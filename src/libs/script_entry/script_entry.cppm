/// @file
/// @brief A granted program that is a script of the folder a command runs in: `<label>:./<path>`.
///
/// The label says which folder's script is meant, such as one repository's: two repositories have two files at one
/// path. Centurion compares it and does not know what it stands for. The path is looked up in the folder a command
/// runs in, at every call.
export module centurion.script_entry;

import std;

namespace centurion::script_entry {

/// The most bytes of a label.
export inline constexpr std::size_t max_label_bytes = 128;
/// The most bytes of a whole entry: what a question and the list of approvals can show.
export inline constexpr std::size_t max_entry_bytes = 1024;

/// The two parts of an entry, as views into it.
export struct parts {
  std::string_view label_; ///< Which script this is.
  std::string_view path_;  ///< `./` and the path in the folder the command runs in.
};

/// Whether @p entry is written as a script's entry, well or badly: it is not an absolute path and holds `:./`.
/// @param entry The entry.
/// @return `true` when it is.
export [[nodiscard]] auto written_as_script(std::string_view entry) -> bool;

/// Reads an entry. The label is 1 to `max_label_bytes` of letters, digits and `._/-` and does not start with `/`. The
/// path is `./` and one part or more, none of them empty, `.` or `..`, without control characters, and does not end in a
/// space.
/// @param entry The entry.
/// @return Its parts, or nothing when it is not a script's entry.
export [[nodiscard]] auto read(std::string_view entry) -> std::optional<parts>;

} // namespace centurion::script_entry
