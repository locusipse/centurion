/// @file
/// @brief The folders and programs a run may be granted on this machine, kept in `config.toml`, and the question a start
/// is held with when its bundle needs one that is not listed.
///
/// A list entry is a table: `[grant_folder."<label>"]` or `[grant_program."<label>"]` with `path`. A folder entry covers
/// the folder and what is under it; a program entry covers that one file, and a folder never covers a program. An entry's
/// path is compared as it is written; what a start asks for is resolved first, so a link that comes to lead elsewhere is
/// asked about again. The list is read at every start. It decides what a run is granted, not what a granted program does.
export module centurion.host.grant_list;

import std;
import centurion.engine.runtime;
import centurion.engine.store;

export namespace centurion::host::grant_list {

/// The key of the gate a held start is shown as; also the engine's command key of the question.
inline constexpr std::string_view gate_key = "start.grants";
/// The gate's name.
inline constexpr std::string_view gate_name = "grants";
/// The prompt of the engine's question, which the gate is found by.
inline constexpr std::string_view gate_prompt = "centurion gate start.grants";
/// The bytes of one path, at most.
inline constexpr std::size_t max_path_bytes = 1024;
/// How long an approval written by a daemon waits for another writer of `config.toml`: its thread does the daemon's work.
inline constexpr auto daemon_wait = std::chrono::milliseconds{3'000};
/// How long a command at a terminal waits for another writer, having said that it waits.
inline constexpr auto terminal_wait = std::chrono::milliseconds{60'000};
/// The folders and programs one start may need, at most.
inline constexpr std::size_t max_items = 32;

/// What an entry or a need is.
enum class kind : std::uint8_t {
  folder,  ///< A folder a run works in or reads.
  program, ///< A program a run starts.
};

/// One folder or program a grant names.
struct item {
  kind        kind_{kind::folder}; ///< What it is.
  std::string path_;               ///< The resolved path: what is shown, listed and granted.
  std::string asked_;              ///< The path as the grant wrote it.

  /// Compares every member.
  /// @return Whether every member is equal.
  auto operator==(item const&) const -> bool = default;
};

/// One entry of the list.
struct entry {
  std::string label_;              ///< The name it is removed by.
  kind        kind_{kind::folder}; ///< What it is.
  std::string path_;               ///< The path as written.
  std::size_t line_{0};            ///< The line of `path`.
};

/// The folders and programs the grants of a start name, resolved, each once, folders first and each group by path. A
/// capability this does not know is refused, so that none reaches a folder unseen.
/// @param grants The grants a run would hold.
/// @return The items; or why no start holds these grants: limits that are not valid, or a path that cannot be shown as it
/// is (a control or direction character, not UTF-8, over `max_path_bytes`, a space at its end).
[[nodiscard]] auto asks(std::span<engine::store::capability_grant const> grants) -> std::expected<std::vector<item>, std::string>;

/// Reads the list from a `config.toml`.
/// @param config The file; one that does not exist is an empty list.
/// @return The entries; or why the file cannot be read as a list, naming the file and line.
[[nodiscard]] auto load(std::filesystem::path const& config) -> std::expected<std::vector<entry>, std::string>;

/// The items no entry covers.
/// @param needed What a start needs.
/// @param listed The list.
/// @return Those of @p needed that are not covered, in order.
[[nodiscard]] auto missing(std::span<item const> needed, std::span<entry const> listed) -> std::vector<item>;

/// The text a person is asked with. It says of a folder that is the home folder, holds it or is the whole disk that it
/// gives all of that, and of an agent grant which vendors it allows and whether the agent may run any command.
/// @param bundle The bundle, as `name@version`.
/// @param items What is missing.
/// @param grants The grants the start would hold.
/// @param config The file an approval is written to.
/// @param needed_by Who needs each of @p items, in words, in the same order; none says nothing.
/// @return The text.
[[nodiscard]] auto question(std::string_view bundle, std::span<item const> items,
                            std::span<engine::store::capability_grant const> grants, std::filesystem::path const& config,
                            std::span<std::string const> needed_by = {}) -> std::string;

/// The lines that list @p items, for a person who writes them into `config.toml` by hand.
/// @param items The folders and programs.
/// @param listed The list, so that no label is taken twice.
/// @return One table with its `path` for each item.
[[nodiscard]] auto table_lines(std::span<item const> items, std::span<entry const> listed) -> std::string;

/// What an approval of a shown question adds now: the needs of the run that are not listed, each of which @p shown names.
/// @param shown The text the person was asked with.
/// @param grants The grants the held run would hold.
/// @param config The list's file.
/// @return The items to add, none when the list covers all; or why this answer can no longer be taken.
[[nodiscard]] auto approvable(std::string_view shown, std::span<engine::store::capability_grant const> grants,
                              std::filesystem::path const& config) -> std::expected<std::vector<item>, std::string>;

/// Adds entries for @p items in one edit of the file; one already covered is left out.
/// @param config The file.
/// @param items The folders and programs.
/// @param limit How long to wait for another writer of the file.
/// @return Success, or why the file could not be written.
[[nodiscard]] auto add(std::filesystem::path const& config, std::span<item const> items, std::chrono::milliseconds limit)
    -> std::expected<void, std::string>;

/// Takes an entry out. Comment lines stay.
/// @param config The file.
/// @param label The entry's label.
/// @param limit How long to wait for another writer of the file.
/// @return The entries that were removed, one for each table that has the label; none when no entry has it; or why the file
/// could not be changed.
[[nodiscard]] auto remove(std::filesystem::path const& config, std::string_view label, std::chrono::milliseconds limit)
    -> std::expected<std::vector<entry>, std::string>;

/// The engine's check of a start: nothing to ask when the list covers what the run needs, else one question for all that is
/// missing, recorded as the gate `start.grants` of the run in Centurion's store. A path that is not there is refused rather
/// than asked about.
/// @param config The list's file.
/// @param store_file Centurion's store.
/// @param identity The engine database the store belongs to.
/// @return The check.
[[nodiscard]] auto start_check(std::filesystem::path config, std::filesystem::path store_file, std::string identity)
    -> engine::runtime::start_check;

} // namespace centurion::host::grant_list
