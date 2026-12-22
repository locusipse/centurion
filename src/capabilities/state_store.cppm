/// @file
/// @brief Centurion's own store of worktree states: one bare repository for each root run, outside the repository.
///
/// A call's worktree is committed here, never in the repository's git directory. A call that may read that directory
/// would otherwise read every run's states, and the repository's configuration (a clean filter, a hook) would run in
/// the host's git when it records one. The store borrows the repository's objects through `objects/info/alternates`
/// and writes only its own, so a state commit has its parent in the repository and removing the store leaves the
/// repository as it was. Every git command here names the store with `GIT_DIR` and the worktree with `GIT_WORK_TREE`,
/// reads no configuration but its own (an empty global one, no system one) and uses a private index file.
///
/// Every git command here is given the confinement it needs and nothing more: it reads the worktree and the repository's
/// objects and writes the store and the private index, so a worktree that a process is still writing cannot make git store
/// a file outside the worktree.
///
/// The module runs no process itself: the caller passes the function that runs `git`, which runs it confined as told. The
/// caller holds the root run's lock around every call.
export module centurion.capabilities.state_store;

import std;
import centurion.capabilities.git_sandbox;

namespace centurion::capabilities::state_store {

/// A process environment: names and values.
export using environment = std::vector<std::pair<std::string, std::string>>;

/// What a git command of the store may touch: the worktree and the objects to read, the store and the private index to
/// write.
export using confinement = git_sandbox::confinement;

/// What one run of `git` ended with.
export struct git_result {
  int         exit_{}; ///< Its exit status.
  std::string out_;    ///< Its standard output with the trailing line ends cut.
};

/// Runs `git` with @p arguments and exactly @p env, in no particular directory, waiting at most @p timeout, and
/// confined to @p allowed: it must not read or write anything else.
/// @return What it ended with, or nothing when it could not be run or was stopped.
export using git_runner =
    std::function<std::optional<git_result>(std::vector<std::string> const& arguments, environment const& env,
                                            std::chrono::milliseconds timeout, confinement const& allowed)>;

/// What a merge of two states made.
export struct merged {
  std::string              tree_;      ///< The merged tree, which holds the conflicts' markers when the merge is not clean.
  bool                     clean_{};   ///< Whether the merge had no conflict.
  std::vector<std::string> conflicts_; ///< The paths in conflict, in git's order; none when clean.
};

/// The path of a root run's store: `<states_root>/<root_run_id>.git`.
/// @param states_root The directory that holds the stores.
/// @param root_run_id The root run's id.
/// @return The path.
export [[nodiscard]] auto path_of(std::filesystem::path const& states_root, std::string_view root_run_id)
    -> std::filesystem::path;

/// One root run's store, open for use.
export class store {
public:
  /// @param git Runs git.
  /// @param base The environment git runs in; the store adds its own variables to it.
  /// @param path The store's directory, which exists.
  store(git_runner git, environment base, std::filesystem::path path);

  /// @return The store's directory.
  [[nodiscard]] auto path() const -> std::filesystem::path const&;

  /// Records the state of @p worktree, its tracked changes and its untracked files that its own `.gitignore` files do not
  /// ignore, as a commit whose parent is @p parent, with the fixed author `Centurion <centurion@localhost>` and the
  /// date 2000-01-01, so one state is one commit. The worktree's own index is never touched: the state is read through
  /// @p index, a private file that is removed again. A state whose tree is @p parent's is @p parent itself.
  /// @param worktree The worktree to record.
  /// @param index A private index file's path.
  /// @param head The commit the worktree was cut from; the tree the worktree's tracked files are compared with.
  /// @param parent The commit the state follows: @p head, or an earlier state.
  /// @return The commit, or nothing when git failed.
  [[nodiscard]] auto record(std::filesystem::path const& worktree, std::filesystem::path const& index, std::string_view head,
                            std::string_view parent) const -> std::optional<std::string>;

  /// Sets @p worktree, which holds @p from exactly, to @p state: files that differ are rewritten, files @p state does
  /// not have are removed and files only it has are created. The worktree's own index is never touched.
  /// @param worktree The worktree to set.
  /// @param index A private index file's path.
  /// @param from The commit or state the worktree holds.
  /// @param state The commit or state to set it to.
  /// @return Whether it was set.
  [[nodiscard]] auto restore(std::filesystem::path const& worktree, std::filesystem::path const& index, std::string_view from,
                             std::string_view state) const -> bool;

  /// Points @p ref in the store at @p commit.
  /// @param ref A full ref name, such as `refs/centurion/calls/<activity>`.
  /// @param commit A commit of the store.
  /// @return Whether the ref was written.
  [[nodiscard]] auto point(std::string_view ref, std::string_view commit) const -> bool;

  /// The commit @p ref names in the store.
  /// @param ref A full ref name.
  /// @return The commit, or nothing when the ref does not exist.
  [[nodiscard]] auto resolve(std::string_view ref) const -> std::optional<std::string>;

  /// Copies the commit that @p source_ref names in another store, with the history this store lacks, and points @p ref here at
  /// it. The other store is only read. A commit that history shares with the repository is not copied: the repository holds it.
  /// @param from The other store's directory.
  /// @param source_ref A full ref name in @p from.
  /// @param ref The full ref name to point here.
  /// @return Whether the commit is now in this store under @p ref.
  [[nodiscard]] auto fetch(std::filesystem::path const& from, std::string_view source_ref, std::string_view ref) const -> bool;

  /// Whether the repository the store borrows from holds @p commit itself, so that a commit only a store has does not count.
  /// @param commit A commit id.
  /// @return Whether it is an object of the repository.
  [[nodiscard]] auto repository_has(std::string_view commit) const -> bool;

  /// Merges two states three ways, in the store alone: the merged blobs and tree are written to the store, no ref is made, and
  /// neither a worktree nor the repository is read or changed. No attribute file is read, from the host or from either state, so
  /// a merge driver a state's `.gitattributes` names (the `union` driver would hide a conflict) never runs, and the
  /// store's own configuration names no driver. A conflict is a result; a git that fails or is stopped is not.
  /// @param base The commit both states come from.
  /// @param ours The state that stands.
  /// @param theirs The state to bring in.
  /// @return The merge, or nothing when an id is not a commit of the store or git failed.
  [[nodiscard]] auto merge(std::string_view base, std::string_view ours, std::string_view theirs) const -> std::optional<merged>;

  /// Commits @p tree with the fixed author `Centurion <centurion@localhost>` and the date 2000-01-01, so the same tree with the
  /// same parents is the same commit. Nothing but the store is written.
  /// @param tree A tree of the store.
  /// @param parents The commits it follows, in order.
  /// @return The commit, or nothing when git failed.
  [[nodiscard]] auto commit(std::string_view tree, std::vector<std::string> const& parents) const -> std::optional<std::string>;

  /// The tree of a commit.
  /// @param commit A commit id.
  /// @return The tree, or nothing when it is not a commit of the store.
  [[nodiscard]] auto tree_of(std::string_view commit) const -> std::optional<std::string>;

  /// The parents of a commit, in order.
  /// @param commit A commit id.
  /// @return The parents (none for a root commit), or nothing when it is not a commit of the store.
  [[nodiscard]] auto parents_of(std::string_view commit) const -> std::optional<std::vector<std::string>>;

  /// How many paths differ between two commits.
  /// @param from A commit id.
  /// @param to A commit id.
  /// @return The count, or nothing when git failed.
  [[nodiscard]] auto changed(std::string_view from, std::string_view to) const -> std::optional<std::size_t>;

private:
  [[nodiscard]] auto commit_state(std::filesystem::path const& worktree, std::filesystem::path const& index,
                                  std::string_view head, std::string_view parent) const -> std::optional<std::string>;
  [[nodiscard]] auto environment_for(std::filesystem::path const& worktree, std::filesystem::path const& index) const
      -> environment;
  [[nodiscard]] auto run(std::vector<std::string> arguments, environment const& env, confinement const& allowed,
                         std::chrono::milliseconds timeout = std::chrono::seconds{30}) const -> std::optional<std::string>;
  /// Like `run`, with the exit status: a git that ran and failed is a result, not nothing.
  [[nodiscard]] auto run_reporting(std::vector<std::string> arguments, environment const& env, confinement const& allowed,
                                   std::chrono::milliseconds timeout = std::chrono::seconds{30}) const
      -> std::optional<git_result>;
  /// What a command that names only the store may read and write: the objects it borrows, and the store.
  [[nodiscard]] auto store_only() const -> confinement;
  /// The environment of a command that names only the store: its own directory, its scratch and no other configuration.
  [[nodiscard]] auto lookup_environment() const -> environment;
  /// The objects the store borrows, from its `objects/info/alternates`.
  [[nodiscard]] auto borrowed() const -> std::vector<std::filesystem::path>;

  git_runner            _git;
  environment           _base;
  std::filesystem::path _path;
};

/// Opens a root run's store, making it when it is not there: the states directory and the store mode 0700, a bare
/// repository with no hook or template, and `objects/info/alternates` naming @p objects. A store that exists must
/// already name @p objects.
/// @param git Runs git.
/// @param base The environment git runs in.
/// @param states_root The directory that holds the stores.
/// @param root_run_id The root run's id.
/// @param objects The repository's object directory, borrowed read-only.
/// @return The store, or nothing when it could not be made or is not this repository's.
export [[nodiscard]] auto open(git_runner git, environment base, std::filesystem::path const& states_root,
                               std::string_view root_run_id, std::filesystem::path const& objects) -> std::optional<store>;

} // namespace centurion::capabilities::state_store
