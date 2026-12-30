/// @file
/// @brief The list of changes of Centurion's tools, and the check that reads workflows against it.
///
/// A release carries its own list (`src/tools/changes.json`, built in): each tool added, changed, split, announced or removed,
/// and, for each function of the workflow library, the tools it calls. The check reads a bundle's `bundle.json` and `.lua`
/// files as text. It runs nothing, opens no database and calls no model. What it cannot read from the text it reports as
/// `cannot_tell`, never as fine.
export module centurion.host.tool_changes;

import std;

namespace centurion::host::tool_changes {

/// One change of one tool.
export struct entry {
  std::string              tool_{};          ///< `centurion.agent@1`, `agent.run`, `wf.parallel`, `manifest@1`.
  std::string              kind_{};          ///< `activity`, `capability`, `library`, `bundle`, `surface` or `manifest`.
  std::string              change_{};        ///< `added`, `changed`, `split`, `announced` or `removed`.
  std::string              in_{};            ///< The release the change is in, or that the tool goes in.
  std::string              announced_in_{};  ///< The release that announced it, or empty.
  std::string              what_{};          ///< One sentence.
  std::string              digest_{};        ///< Of a changed thing as it is now; the repository's test compares it.
  std::vector<std::string> replaced_by_{};   ///< What stands in its place.
  std::vector<std::string> instead_of_{};    ///< For `added`: what the new tool improves on.
  std::vector<std::string> unless_listed_{}; ///< A manifest that lists one of these in `children` needs no change.
  bool                     must_change_{};   ///< Whether a workflow that uses the tool must change.
  bool                     unseen_{};        ///< A change of behaviour that no name or digest shows.
};

/// One tool a function of the library calls, and the argument that decides it.
export struct use_rule {
  std::string tool_;     ///< The activity or child bundle.
  int         argument_; ///< The deciding argument, from 1; zero when none decides.
  std::string field_;    ///< A field of that argument's table, or empty when the argument itself decides.
  std::string is_;       ///< With a field, `set` or `unset`; without, the literal the argument is, such as `nil` or `2`.
  bool        thunks_{}; ///< The field is in the options the thunks of a parallel return.
};

/// The list of changes.
export struct change_list {
  std::vector<entry>                                        entries_; ///< In the file's order.
  std::map<std::string, std::vector<use_rule>, std::less<>> library_; ///< By function or constant, without `wf.`.
};

/// The list this program was built with.
/// @return The text of `changes.json`.
export [[nodiscard]] auto built_in_text() -> std::string_view;

/// Reads a list.
/// @param text The text of a `changes.json`.
/// @param fallback Where the library's table comes from when the text has none, or null.
/// @return The list, or what is wrong with the text.
export [[nodiscard]] auto parse_list(std::string_view text, change_list const* fallback = nullptr)
    -> std::expected<change_list, std::string>;

/// The list this program was built with, read.
/// @return The list, or what is wrong with it.
export [[nodiscard]] auto built_in() -> std::expected<change_list, std::string>;

/// One Lua file of a bundle.
export struct lua_file {
  std::string path_; ///< Relative to the bundle.
  std::string text_; ///< Its content.
};

/// A tool a bundle uses, as its text says.
export struct use {
  std::string tool_;  ///< The tool.
  std::string where_; ///< `bundle.json` or `file.lua:line`.
};

/// Something the text does not say: a name or a deciding argument made at run time, or the library passed around.
export struct doubt {
  std::string              why_;   ///< What cannot be read.
  std::string              where_; ///< `file.lua:line`.
  std::vector<std::string> kinds_; ///< It may be any tool of these kinds.
  std::vector<std::string> tools_; ///< And any of these.
};

/// What the text of a bundle shows.
export struct reading {
  std::vector<use>         uses_;     ///< Each tool it names or reaches through the library.
  std::vector<doubt>       doubts_;   ///< What could not be read.
  std::vector<std::string> children_; ///< The manifest's `children`.
};

/// Reads a bundle's uses: its manifest, its entry and the modules they require.
/// @param manifest The text of `bundle.json`.
/// @param files Its files, as `read_bundle` gives them.
/// @param list Gives the tools behind each function of the library.
/// @return What the text shows, or why it cannot be read: an unknown form, a missing file or one that is not Lua.
export [[nodiscard]] auto read_uses(std::string_view manifest, std::span<lua_file const> files, change_list const& list)
    -> std::expected<reading, std::string>;

/// Adds what a kept copy of the library may call that this program's library does not: a bundle runs with the copy it
/// was installed with, and the list gives the tools of this program's functions.
/// @param read A reading of the bundle; it gets one doubt for each function it uses whose copy names another tool.
/// @param kept The copy the bundle runs with.
/// @param current This program's `lua/workflow.lua`.
export void kept_library(reading& read, std::string_view kept, std::string_view current);

/// One thing the check says of a workflow.
export struct finding {
  std::string              finding_;     ///< `must_change`, `could_use` or `cannot_tell`.
  std::string              tool_;        ///< The changed tool; for `cannot_tell`, the first it may be.
  std::string              before_;      ///< For `must_change`, the release it must change before.
  bool                     stops_{};     ///< Whether it no longer works in this release.
  std::string              what_;        ///< The entry's sentence, or what cannot be read.
  std::string              where_;       ///< Where the use is.
  std::vector<std::string> replaced_by_; ///< For `must_change`; for `cannot_tell` the tools it may be.
};

/// Whether a release is at or before another: dotted numbers.
/// @param release `0.5.0`.
/// @param current `0.5.0`.
/// @return True when it is.
export [[nodiscard]] auto reached(std::string_view release, std::string_view current) -> bool;

/// Judges a reading against the list.
/// @param read What the bundle uses.
/// @param list The list.
/// @param current The release of this program.
/// @return The findings; none means fine.
export [[nodiscard]] auto judge(reading const& read, change_list const& list, std::string_view current) -> std::vector<finding>;

/// A bundle's text.
export struct bundle_text {
  std::filesystem::path directory_; ///< Its folder.
  std::string           name_;      ///< The manifest's name, or the folder's.
  std::uint64_t         version_{}; ///< The manifest's version, or zero.
  std::string           manifest_;  ///< The text of `bundle.json`.
  std::vector<lua_file> files_;     ///< Every `.lua` file of the folder, and the entry whatever its name.
};

/// Reads one bundle's folder.
/// @param directory A folder with a `bundle.json`.
/// @return Its text, or why it cannot be read.
export [[nodiscard]] auto read_bundle(std::filesystem::path const& directory) -> std::expected<bundle_text, std::string>;

/// The bundles of a folder: the folder itself when it holds a `bundle.json`, else the folders directly in it that do.
/// @param folder The folder.
/// @return Their folders in name order, or why there is none.
export [[nodiscard]] auto bundle_folders(std::filesystem::path const& folder)
    -> std::expected<std::vector<std::filesystem::path>, std::string>;

/// What a build serves, or a release served: each tool by kind and name, with the digest of its contract and code. A name
/// alone, such as a function of the library, has an empty digest.
export using served_tools = std::map<std::pair<std::string, std::string>, std::string>;

/// The functions of the library's source: each `function wf.NAME` and each `wf.tools.NAME`.
/// @param source The text of `lua/workflow.lua`.
/// @return Their names with `wf.`.
export [[nodiscard]] auto library_functions(std::string_view source) -> std::vector<std::string>;

/// The library's constants that each function reads, directly or through other functions of the source: its `wf.` names in
/// capitals. The test of the library's table compares them with it.
/// @param source The text of `lua/workflow.lua`.
/// @return For each function, without `wf.`, the values of the `*_ACTIVITY` and `*CHILD_BUNDLE*` constants it reaches.
export [[nodiscard]] auto library_reaches(std::string_view source) -> std::map<std::string, std::set<std::string>, std::less<>>;

/// Writes a release's tools, and the tools its list announced as going later, as `released.json`.
/// @param release The release.
/// @param tools What it serves.
/// @param list Its list of changes, for what it announces.
/// @return The file's text.
export [[nodiscard]] auto write_released(std::string_view release, served_tools const& tools, change_list const& list)
    -> std::string;

/// What differs between a build and the last release and has no entry, what an entry says that no difference shows, and
/// each tool that goes after 0.5.0 without a release before having announced it.
/// @param served What this build serves.
/// @param released The text of `released.json`.
/// @param list The list.
/// @param current This build's release.
/// @return One line for each; none when the list accounts for everything.
export [[nodiscard]] auto unaccounted(served_tools const& served, std::string_view released, change_list const& list,
                                      std::string_view current) -> std::vector<std::string>;

} // namespace centurion::host::tool_changes
