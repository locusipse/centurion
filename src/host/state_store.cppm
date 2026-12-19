/// @file
/// @brief A root run's own store of worktree states: a bare repository beside the run's worktree that keeps the commits
/// Centurion makes of a worktree's state, so the repository the worktree is cut from holds none of them.
///
/// The store is `states/<root run id>.git` in the parent of the worktrees root, beside `evidence/`. It borrows the
/// repository's objects through `objects/info/alternates` and writes only its own. Every command runs with `GIT_DIR` set to the
/// store, `GIT_WORK_TREE` to the worktree, a private `GIT_INDEX_FILE`, `GIT_CONFIG_GLOBAL=/dev/null` and `GIT_CONFIG_NOSYSTEM=1`,
/// so the repository's configuration, hooks and filters are never read by what writes a state. A state is the worktree's tracked
/// changes and untracked files that are not ignored, as a commit on top of the worktree's `HEAD`.
export module centurion.host.state_store;

import std;

namespace centurion::host::state_store {

/// One root run's store.
export struct handle {
  std::filesystem::path git_dir_; ///< The bare repository: `states/<root run id>.git`.
  std::filesystem::path program_; ///< The absolute `git` that runs every command.
  std::filesystem::path objects_; ///< The repository's object directory, which the store borrows.
};

/// A recorded state.
export struct recorded {
  std::string base_commit_;  ///< The commit the worktree stands at.
  std::string state_commit_; ///< The state: `base_commit_` itself when the worktree holds nothing else.
  std::string ref_;          ///< The ref in the store that names it.
};

/// Where the store of a root run is: `states/<root run id>.git` in the parent of the directory that holds the run's worktree.
/// @param worktree The root run's worktree, `<worktrees root>/<root run id>`.
/// @return The path of the bare repository; it need not exist.
export [[nodiscard]] auto path_of(std::filesystem::path const& worktree) -> std::filesystem::path;

/// The ref that names the state recorded after a call.
/// @param activity_id The calling activity.
/// @return `refs/centurion/states/<activity id>`.
export [[nodiscard]] auto state_ref(std::string_view activity_id) -> std::string;

/// Opens a store, making it when it does not exist: a bare repository with mode 0700 and the repository's objects as its
/// alternates. A store that exists is reused as it is.
/// @param git_dir Where the store is, from `path_of`.
/// @param repository The repository the worktree is cut from.
/// @param git The absolute `git`.
/// @return The handle, or why the store cannot be had.
export [[nodiscard]] auto open(std::filesystem::path const& git_dir, std::filesystem::path const& repository,
                               std::filesystem::path const& git) -> std::expected<handle, std::string>;

/// Opens a store that must already exist, to read from it. The repository is the one the store borrows from, named by its
/// alternates.
/// @param git_dir The store.
/// @param git The absolute `git`.
/// @return The handle, or why it cannot be opened.
export [[nodiscard]] auto open_existing(std::filesystem::path const& git_dir, std::filesystem::path const& git)
    -> std::expected<handle, std::string>;

/// Records the state of @p worktree as a commit on top of its `HEAD`, through a private index so the worktree's own index is
/// untouched, with a fixed author and date, and points @p ref at it. A worktree that holds nothing beyond `HEAD` has `HEAD`
/// itself for its state.
/// @param where The store.
/// @param worktree The worktree to record.
/// @param ref The ref to point at the state.
/// @return The state, or nothing when a command failed.
export [[nodiscard]] auto record(handle const& where, std::filesystem::path const& worktree, std::string_view ref)
    -> std::optional<recorded>;

/// Copies the state a ref names from another store into @p into, with its history that @p into lacks, and points the same ref at
/// it. The source is not changed.
/// @param into The store that receives it.
/// @param from The store that has it.
/// @param ref The ref to copy.
/// @return Whether the state is now in @p into.
export [[nodiscard]] auto fetch(handle const& into, std::filesystem::path const& from, std::string_view ref) -> bool;

/// Whether the repository the store borrows from still has a commit.
/// @param where The store.
/// @param commit A commit id.
/// @return Whether the commit is an object of the repository.
export [[nodiscard]] auto has_commit(handle const& where, std::string_view commit) -> bool;

/// Adds a detached worktree of the repository at a commit, as the agent runner makes a root run's worktree.
/// @param where The store, which names the `git` to run.
/// @param repository The repository the worktree is cut from.
/// @param path Where the worktree goes; it must not exist.
/// @param base The commit it stands at.
/// @return Whether the worktree was added.
export [[nodiscard]] auto add_worktree(handle const& where, std::filesystem::path const& repository,
                                       std::filesystem::path const& path, std::string_view base) -> bool;

/// Sets @p worktree, which stands at @p base, to the state @p state: the files of the state replace those of the base, through a
/// private index, as `read-tree -m -u` does, and the worktree's own index is left as it was, so the changes show in `git status`.
/// @param where The store that holds @p state.
/// @param worktree A worktree standing at @p base.
/// @param base The commit the worktree stands at.
/// @param state A state recorded on top of @p base.
/// @return Whether the worktree now holds the state.
export [[nodiscard]] auto restore(handle const& where, std::filesystem::path const& worktree, std::string_view base,
                                  std::string_view state) -> bool;

} // namespace centurion::host::state_store
