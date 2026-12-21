/// @file
/// @brief The read-only workspace snapshot of `centurion.workspace@1`: the contract of the
/// `workspace.changes` capability and the bounded, hardened git read that fills it.
///
/// The snapshot describes the root run's existing worktree: the files that differ from where the worktree began, with
/// their counts, and one unified diff that includes untracked files that are not ignored. It reads the worktree and
/// writes nothing in it or in the repository: the diff is built in a private temporary index and object directory. Git
/// runs with an explicit environment and with hooks, the file-system monitor, external diff and textconv off. A symlink is
/// read as a symlink: the worktree is made with the repository's own `core.symlinks`, and no caller overrides it.
module;

#include <cstddef>

export module centurion.capabilities.workspace_changes;

import std;

namespace centurion::capabilities::workspace_changes {

/// The capability a bundle is granted to call `centurion.workspace@1`.
export inline constexpr std::string_view capability_name = "workspace.changes";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "workspace.changes/git@1";

/// Encoded result bytes, at most.
export inline constexpr std::size_t max_result_bytes = 65'536;
/// Diff bytes, at most, before JSON escaping.
export inline constexpr std::size_t max_diff_bytes = 32'768;
/// Files listed, at most.
export inline constexpr std::size_t max_files = 256;
/// Bytes of one listed path, at most; a longer path is cut and marked.
export inline constexpr std::size_t max_path_bytes = 1'024;
/// Encoded bytes of the file list, at most, so the diff keeps room.
export inline constexpr std::size_t max_files_bytes = 32'768;
/// Bytes of a call's label, at most.
export inline constexpr std::size_t max_label_bytes = 128;
/// Bytes of a probed branch name, at most.
export inline constexpr std::size_t max_branch_bytes = 128;
/// Bytes of a snapshot's call key, at most.
export inline constexpr std::size_t max_key_bytes = 64;

/// The canonical (minified) input schema of `centurion.workspace@1`. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The canonical schema of the `workspace.changes` grant limits.
/// @return The schema's canonical text.
export [[nodiscard]] auto limits_schema_json() -> std::string_view;
/// The lowercase SHA-256 of `input_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto input_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `result_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto result_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `limits_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto limits_schema_sha256() -> std::string;

/// The closed grant limits of `workspace.changes`: the repository whose worktree may be read.
export struct limits {
  std::string repository_; ///< Absolute, normalized path of the repository the worktree is cut from.
};

/// Validates grant limits: exactly `repository`, checked as `agent.run` checks it (`agent_contract::repository_path`).
/// The check is lexical; `agent_contract::verify_repository` checks the disk.
/// @param limits_json The grant's limits object.
/// @return The limits, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string>;

/// A validated call: a snapshot of the worktree under a key, or a probe of the repository for a branch.
export struct call_input {
  std::string                label_;  ///< At most 128 bytes of UTF-8 without control characters; names the call.
  std::optional<std::string> key_;    ///< A snapshot's key, 1 to 64 characters of letters, digits and `._-`; none for a probe.
  std::optional<std::string> branch_; ///< A probe's branch name; none for a snapshot.
};

/// Validates one call's input, which is exactly one of two shapes:
/// - a snapshot, `{label, key}`: `label` a UTF-8 string of at most 128 bytes without control characters, `key` 1 to 64
///   characters of letters, digits and `._-`, the workflow's key for the call, under which the snapshot is recorded;
/// - a probe, `{label, branch}`: `branch` a plain branch name (a letter or digit first, then letters, digits and `._/-`, at
///   most 128 bytes, no `..`, `//`, `/.`, no end of `/`, `.` or `.lock`). A probe reads no worktree: it asks whether the
///   repository has that branch, and records nothing.
/// @param input_json The activity's input object.
/// @return The call, or a fixed reason.
export [[nodiscard]] auto validate_input(std::string_view input_json) -> std::expected<call_input, std::string>;

/// One changed file.
export struct file_change {
  std::string   path_;               ///< The path as git printed it, valid UTF-8 (invalid bytes become U+FFFD).
  char          status_{'M'};        ///< `A`, `M`, `D`, `T`, or `?` for an untracked file that is not ignored.
  std::uint64_t added_{0};           ///< Lines added; 0 for a binary file.
  std::uint64_t removed_{0};         ///< Lines removed; 0 for a binary file.
  bool          uncommitted_{false}; ///< The worktree differs from HEAD at this path: no commit holds it.
};

/// What a snapshot holds before the caps are applied.
export struct changes {
  std::string              base_commit_;      ///< The 40-hex commit the worktree began at.
  std::string              head_;             ///< The 40-hex commit of HEAD in the worktree.
  std::vector<file_change> files_;            ///< Every changed file, in path order.
  std::string              diff_;             ///< The unified diff, any size, any bytes.
  bool                     truncated_{false}; ///< True when the reader already cut something (output over its read bound).
};

/// Replaces each byte that is not part of well-formed UTF-8 with U+FFFD.
/// @param text Any bytes.
/// @return Valid UTF-8.
export [[nodiscard]] auto sanitize_utf8(std::string_view text) -> std::string;

/// The length of the longest prefix of valid UTF-8 @p text that is at most @p most bytes and ends on a character boundary.
/// @param text Valid UTF-8.
/// @param most The byte bound.
/// @return The prefix length.
export [[nodiscard]] auto cut_length(std::string_view text, std::size_t most) -> std::size_t;

/// Applies the caps and encodes a snapshot as the result of `centurion.workspace@1`: at most 256 files, paths cut at
/// 1,024 bytes (marked with `path_truncated`), the file list within 32 KiB, a diff of at most 32 KiB cut on a UTF-8
/// boundary, and the whole encoding within 65,536 bytes. `truncated` is true when any cap cut something.
/// @param value The snapshot.
/// @return The result JSON, at most 65,536 bytes.
export [[nodiscard]] auto encode(changes value) -> std::string;

/// The result of a call that found no worktree: `{"error":"no_worktree"}`.
/// @return The result JSON.
export [[nodiscard]] auto no_worktree_json() -> std::string;
/// The result of a call whose git read failed: `{"error":"git_failed"}`.
/// @return The result JSON.
export [[nodiscard]] auto git_failed_json() -> std::string;

/// Where and how a snapshot reads.
export struct request {
  std::filesystem::path                 worktree_;   ///< The root run's worktree directory.
  std::filesystem::path                 repository_; ///< The granted repository the worktree must belong to.
  std::filesystem::path                 git_{};      ///< Absolute `git`; else /usr/bin/git.
  std::stop_token                       stop_{};     ///< Cancels the read.
  std::chrono::steady_clock::time_point deadline_{std::chrono::steady_clock::time_point::max()}; ///< When it must be done.
};

/// Reads the snapshot. It blocks until git has finished, so the capability calls it on its own thread. A missing
/// worktree gives `no_worktree`; a worktree that is not a work tree of the granted repository, any git failure, a
/// cancellation and a passed deadline give `git_failed`. It never throws and never writes in the worktree, its index or
/// the repository.
/// @param where The worktree, the repository and the bounds.
/// @return The result JSON, at most 65,536 bytes.
export [[nodiscard]] auto snapshot(request const& where) -> std::string;

/// Whether the granted repository has the local branch @p branch: `{"branch_exists":true}` or `{"branch_exists":false}`. It
/// runs `git for-each-ref` in the repository with the explicit environment of the snapshot, hooks and the
/// file-system monitor off, and needs no worktree, so it answers before the first agent call made one. It writes nothing. A
/// branch that is not plain, a git that fails or does not exist, a cancellation and a passed deadline give `git_failed`.
/// @param where The repository, the git and the bounds; the worktree is not used.
/// @param branch A plain branch name.
/// @return The result JSON.
export [[nodiscard]] auto branch_exists(request const& where, std::string_view branch) -> std::string;

/// The git blob id of @p bytes, in the object format of the repository the worktree belongs to (40 lowercase hex digits for
/// SHA-1, 64 for SHA-256): what `git hash-object` prints, with no filter and no end-of-line conversion, so it equals the id
/// the repository holds for a file with those bytes. The worktree must be the top of a work tree of the
/// granted repository, as for `snapshot`. The bytes are written to a private temporary file; nothing is written in the
/// worktree, its index or the repository, and git runs with the explicit environment of the snapshot. It never throws.
/// @param where The worktree, the repository and the bounds.
/// @param bytes The content to name.
/// @return The blob id, or nothing when the worktree is not a work tree of the repository or git fails.
export [[nodiscard]] auto blob_id(request const& where, std::string_view bytes) -> std::optional<std::string>;

/// What one read-only git command printed.
export struct git_output {
  int         code_{};     ///< Its exit status.
  std::string out_;        ///< Its standard output, at most the limit asked for.
  bool        cut_{false}; ///< It wrote more than the limit; the rest was dropped and git was stopped.
};

/// Runs one read-only git command in @p where's worktree, with the explicit environment and settings of the snapshot: a
/// private empty HOME, no global or system configuration or attributes, the user's excludes off, hooks, the file-system
/// monitor, the untracked cache and external diff off, no optional locks, no transport allowed and no object fetched from a
/// promisor remote. The worktree's own ignore rules apply. The repository is the granted one's, asked of it as the
/// snapshot asks, and git runs confined as the snapshot's does: it reads the worktree and the repository, and writes only
/// its scratch directory. The worktree's own `.git`, which a process of a call can rewrite, is never read. The caller
/// passes the command and its arguments (such as `ls-files`, `ls-tree`, `cat-file` or a `diff` with
/// `--no-ext-diff --no-textconv`); nothing here checks out, adds or diffs against the worktree, so no filter driver runs.
/// It blocks until git ends, at @p where's token or deadline, or after 60 s. It never throws.
/// @param where The worktree (its real path), the granted repository, the git and the bounds. A request with no
///        repository, or one that does not record the worktree, is refused.
/// @param arguments The command and its arguments, after git's global options.
/// @param limit The most bytes of standard output kept.
/// @return What git printed and its status, or nothing when it could not run or was stopped.
export [[nodiscard]] auto read_git(request const& where, std::vector<std::string> arguments, std::size_t limit)
    -> std::optional<git_output>;

} // namespace centurion::capabilities::workspace_changes
