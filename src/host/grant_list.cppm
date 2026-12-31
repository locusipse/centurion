/// @file
/// @brief The folders and programs a run may be granted on this machine, kept in `config.toml`, and the question a start
/// is held with when its bundle needs one that is not listed.
///
/// A list entry is a table, `[grant_folder."<label>"]` or `[grant_program."<label>"]`, with `path`, `workflow`
/// (`name@version`), `digest` and, for a workflow that starts others, `children`. It holds for that one workflow: the name,
/// the digest of its manifest and own files, and the digest over those it starts must all match. An entry without a
/// workflow or a digest, or with a key this version does not know, holds for nothing.
///
/// A folder entry covers the folder and what is under it; a program entry covers that one file, and a folder never covers
/// a program. An entry's path is compared as it is written; what a start asks for is resolved first, so a link that comes
/// to lead elsewhere is asked about again. The list is read at every start. It decides what a run is granted, not what a
/// granted program does.
export module centurion.host.grant_list;

import std;
import centurion.engine.runtime;
import centurion.host.workflow_folders;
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

/// A workflow that another one starts, itself or through a further one.
struct child {
  std::string   name_;                ///< Its name.
  std::uint64_t version_{};           ///< The listed version.
  std::string   digest_;              ///< The digest of its manifest and own files; empty when it has none.
  bool          installed_{true};     ///< Whether a run could start it now.
  bool          kept_host_modules_{}; ///< It runs with an older copy of Centurion's modules.
};

/// The workflow an approval is asked for and holds for.
struct workflow {
  std::string        name_;                ///< Its name.
  std::uint64_t      version_{};           ///< Its version.
  std::string        digest_;              ///< The digest of its manifest and own files, 64 hexadecimal characters.
  std::vector<child> children_;            ///< Every workflow it starts, also through them, each once.
  bool               kept_host_modules_{}; ///< Itself, as `child::kept_host_modules_`.

  /// The name an entry holds.
  /// @return `name@version`.
  [[nodiscard]] auto qualified() const -> std::string;
};

/// One entry of the list.
struct entry {
  std::string label_;              ///< The name it is removed by.
  kind        kind_{kind::folder}; ///< What it is.
  std::string path_;               ///< The path as written.
  std::size_t line_{0};            ///< The line of `path`.
  std::string workflow_{};         ///< `name@version` of the workflow it holds for.
  std::string digest_{};           ///< That workflow's digest.
  std::string children_{};         ///< The digest over the workflows it starts; empty when it starts none.
  std::string unusable_{};         ///< Why it holds for nothing; empty for one that can hold.
};

/// Whether an entry holds, as far as the workflows of some folders say.
enum class state : std::uint8_t {
  holds,        ///< One of them is exactly the workflow the entry names.
  other_form,   ///< One of them has its name in another form.
  unlisted,     ///< None of them has its name.
  nothing,      ///< The entry itself holds for nothing.
  unseen_child, ///< One of them is the workflow, but starts one that no folder shows, so the folders cannot say.
};

/// Why `carry` left a workflow's approvals where they were.
enum class carry_refusal : std::uint8_t {
  no_target,     ///< The folder of the new workflows has none of its name.
  child_missing, ///< It, as it was or as it is to be, starts one that its folder does not hold.
  no_digest,     ///< It, or one it starts, has no content digest.
  not_listed,    ///< No listed folder holds it, by its digests.
};

/// A workflow that has approvals which were not carried.
struct not_carried {
  std::string              workflow_{}; ///< As it was, `name@version`.
  std::string              to_{};       ///< As it is to be; empty when there is none.
  std::string              why_{};      ///< The reason, in words.
  carry_refusal            reason_{};   ///< The reason.
  std::vector<std::string> missing_{};  ///< For `child_missing`, the workflows not found.
};

/// What `carry` did.
struct carried {
  std::vector<entry>       added_{};       ///< The entries it added.
  std::vector<not_carried> not_carried_{}; ///< The workflows it left, in the order of the old ones.
};

/// The digest over the workflows one starts: SHA-256 of the sorted lines `name@version digest`.
/// @param children The workflows.
/// @return 64 hexadecimal characters, or empty when there are none.
[[nodiscard]] auto children_digest(std::span<child const> children) -> std::string;

/// Whether a workflow can be given an approval: it and every workflow it starts have a digest.
/// @param asking The workflow.
/// @return Success, or which one is missing.
[[nodiscard]] auto complete(workflow const& asking) -> std::expected<void, std::string>;

/// The workflow of a start, as the engine tells it.
/// @param name The bundle's name.
/// @param version Its version.
/// @param digest Its content digest; empty when it was installed before digests were kept.
/// @param children Every bundle it lists, also through its children.
/// @param kept_host_modules Whether its installed copy keeps older host modules.
/// @return The workflow.
[[nodiscard]] auto workflow_of(std::string_view name, std::uint64_t version, std::string_view digest,
                               std::span<engine::runtime::child_content const> children, bool kept_host_modules = false)
    -> workflow;

/// The folders and programs the grants of a start name, resolved, each once, folders first and each group by path. A
/// capability this does not know is refused, so that none reaches a folder unseen.
/// @param grants The grants a run would hold.
/// @return The items; or why no start holds these grants: limits that are not valid, or a path that cannot be shown as it
/// is (a control or direction character, not UTF-8, over `max_path_bytes`, a space at its end).
[[nodiscard]] auto asks(std::span<engine::store::capability_grant const> grants) -> std::expected<std::vector<item>, std::string>;

/// The folders and programs that the grants write and that are not on this machine now. A grant whose limits do not say
/// what it names is left out: `asks` says why no start holds it.
/// @param grants The grants a run would hold.
/// @return Those of them that are not there, as they are written, in `asked_` and `path_`.
[[nodiscard]] auto absent(std::span<engine::store::capability_grant const> grants) -> std::vector<item>;

/// Reads the list from a `config.toml`.
/// @param config The file; one that does not exist is an empty list.
/// @return The entries; or why the file cannot be read as a list, naming the file and line.
[[nodiscard]] auto load(std::filesystem::path const& config) -> std::expected<std::vector<entry>, std::string>;

/// The items no entry covers for one workflow.
/// @param needed What a start needs.
/// @param listed The list.
/// @param asking The workflow that starts.
/// @return Those of @p needed that are not covered, in order.
[[nodiscard]] auto missing(std::span<item const> needed, std::span<entry const> listed, workflow const& asking)
    -> std::vector<item>;

/// The text a person is asked with. It begins with the workflow, its short digest and the workflows it starts; says of a
/// folder that is the home folder, holds it or is the whole disk that it gives all of that, and of an agent grant which
/// vendors it allows and whether the agent may run any command; and says when the list has one of the paths for the same
/// name in another form.
/// @param asking The workflow that asks.
/// @param items What is missing.
/// @param grants The grants the start would hold.
/// @param config The file an approval is written to.
/// @param listed The list.
/// @param needed_by Who needs each of @p items, in words, in the same order; none says nothing.
/// @return The text.
[[nodiscard]] auto question(workflow const& asking, std::span<item const> items,
                            std::span<engine::store::capability_grant const> grants, std::filesystem::path const& config,
                            std::span<entry const> listed = {}, std::span<std::string const> needed_by = {}) -> std::string;

/// The lines that list @p items for one workflow, for a person who writes them into `config.toml` by hand.
/// @param asking The workflow.
/// @param items The folders and programs.
/// @param listed The list, so that no label is taken twice.
/// @return One table for each item.
[[nodiscard]] auto table_lines(workflow const& asking, std::span<item const> items, std::span<entry const> listed) -> std::string;

/// What an approval of a shown question adds now: the needs of the run that are not listed, each of which @p shown names.
/// @param shown The text the person was asked with.
/// @param grants The grants the held run would hold.
/// @param config The list's file.
/// @param asking The held run's workflow as it is now.
/// @return The items to add, none when the list covers all; or why this answer can no longer be taken.
[[nodiscard]] auto approvable(std::string_view shown, std::span<engine::store::capability_grant const> grants,
                              std::filesystem::path const& config, workflow const& asking)
    -> std::expected<std::vector<item>, std::string>;

/// Adds entries for @p items, all for one workflow, in one edit of the file; one already covered is left out.
/// @param config The file.
/// @param asking The workflow.
/// @param items The folders and programs.
/// @param limit How long to wait for another writer of the file.
/// @return Success, or why the file could not be written.
[[nodiscard]] auto add(std::filesystem::path const& config, workflow const& asking, std::span<item const> items,
                       std::chrono::milliseconds limit) -> std::expected<void, std::string>;

/// Takes an entry out. Comment lines stay.
/// @param config The file.
/// @param label The entry's label.
/// @param limit How long to wait for another writer of the file.
/// @return The entries that were removed, one for each table that has the label; none when no entry has it; or why the file
/// could not be changed.
[[nodiscard]] auto remove(std::filesystem::path const& config, std::string_view label, std::chrono::milliseconds limit)
    -> std::expected<std::vector<entry>, std::string>;

/// Takes out every entry of one workflow.
/// @param config The file.
/// @param name The workflow's name, for all its versions, or `name@version`.
/// @param limit How long to wait for another writer of the file.
/// @return The entries that were removed; or why the file could not be changed.
[[nodiscard]] auto remove_workflow(std::filesystem::path const& config, std::string_view name, std::chrono::milliseconds limit)
    -> std::expected<std::vector<entry>, std::string>;

/// What an entry holds for among the workflows of some folders.
/// @param listed The entry.
/// @param folders The workflows.
/// @return Its state.
[[nodiscard]] auto state_of(entry const& listed, std::span<workflow const> folders) -> state;

/// What a person named on the command line for one command, resolved.
/// @param what Whether it names a folder or a program.
/// @param path The path, absolute or from the current directory.
/// @return The item; or why it cannot be allowed: it is not there, is not of that kind, is the whole disk or cannot be
/// shown as it is.
[[nodiscard]] auto allowed_item(kind what, std::string_view path) -> std::expected<item, std::string>;

/// The items the allowed ones do not cover: a folder covers itself and what is under it, a program that one file.
/// @param needed What is needed.
/// @param allowed What one command allows.
/// @return Those of @p needed that are not covered, in order.
[[nodiscard]] auto not_allowed(std::span<item const> needed, std::span<item const> allowed) -> std::vector<item>;

/// The text a person is asked with before evals run. An approval of it holds for that one command and is stored nowhere.
/// @param items What the command line does not cover.
/// @param grants The grants the evals hold.
/// @param needed_by Who needs each of @p items, in words, in the same order.
/// @return The text.
[[nodiscard]] auto eval_question(std::span<item const> items, std::span<engine::store::capability_grant const> grants,
                                 std::span<std::string const> needed_by) -> std::string;

/// The check of a start for a command that allows its folders and programs itself: the list is neither read nor written,
/// no question is recorded, and a start that needs anything else is refused.
/// @param allowed What the command allows.
/// @return The check.
[[nodiscard]] auto allowance_check(std::vector<item> allowed) -> engine::runtime::start_check;

/// The engine's check of a start: nothing to ask when the list covers what the run needs, else one question for all that is
/// missing, recorded as the gate `start.grants` of the run in Centurion's store. A path that is not there is refused rather
/// than asked about.
/// @param config The list's file.
/// @param store_file Centurion's store.
/// @param identity The engine database the store belongs to.
/// @param engine_database The engine's database file: a bundle installed there with a blank that the question would not
///        show is refused. Empty, it is not read.
/// @return The check.
[[nodiscard]] auto start_check(std::filesystem::path config, std::filesystem::path store_file, std::string identity,
                               std::filesystem::path engine_database = {}) -> engine::runtime::start_check;

/// The workflows some folders hold, as an install of them would be told to a start.
struct read_folders {
  std::vector<workflow>    workflows_; ///< Those that can run, in name order.
  std::vector<std::string> problems_;  ///< Why the others were left out.
};

/// The workflows of folders already read, with their digests. A listed workflow is looked for among them by its exact
/// installed name and version; one that is not there counts as not installed.
/// @param found The folders.
/// @return The workflows and what was left out.
[[nodiscard]] auto workflows_of(workflow_folders::catalogue const& found) -> read_folders;

/// The workflows of one folder of workflows, or the one workflow of a bundle's directory.
/// @param folder The folder.
/// @return The workflows, or why none can be read.
[[nodiscard]] auto read_workflows(std::filesystem::path const& folder) -> std::expected<read_folders, std::string>;

/// Gives the approvals of the workflows in @p from to those of the same name in @p to: for each entry whose name, version
/// and digests are a workflow of @p from, the same path for the workflow of @p to. Each workflow is taken by itself; what
/// can be carried is added in one edit, under the file's lock. A target that is not, by its digests, what a listed folder
/// holds under its name and version is not carried, and neither is one that cannot be compared.
/// @param config The `config.toml`.
/// @param from The workflows as they were.
/// @param to The workflows as they are to be.
/// @param listed The workflows of the folders `config.toml` lists.
/// @param limit How long to wait for another edit of the file.
/// @return What was added and what was not carried, or why the file could not be read or changed.
[[nodiscard]] auto carry(std::filesystem::path const& config, std::span<workflow const> from, std::span<workflow const> to,
                         std::span<workflow const> listed, std::chrono::milliseconds limit)
    -> std::expected<carried, std::string>;

} // namespace centurion::host::grant_list
