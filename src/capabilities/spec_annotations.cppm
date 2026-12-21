/// @file
/// @brief The contract of `centurion.store-document@1`: the read of one spec file in a run's worktree as a
/// version named by its git blob id, and the read of one stored comment batch.
///
/// A version call reads one relative path of the root run's worktree without following a link, accepts UTF-8 only, and
/// returns the text, its line count and the blob id the repository would give those bytes, all within 64 KiB. It writes
/// nothing in the worktree, its index or the repository; the capability (`centurion.capabilities.spec_capability`) writes the
/// version and its answers to Centurion's store. A batch call returns a comment batch the store holds. This module holds the
/// contract and the file read; the store is Centurion's, and the effect log keeps the results only as a
/// by-product.
module;

#include <cstddef>

export module centurion.capabilities.spec_annotations;

import std;
import centurion.capabilities.workspace_changes;

namespace centurion::capabilities::spec_annotations {

/// The capability a bundle is granted to call `centurion.store-document@1`.
export inline constexpr std::string_view capability_name = "store.document";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "store.document/git@1";

/// Encoded result bytes, at most; also the largest spec file read.
export inline constexpr std::size_t max_result_bytes = 65'536;
/// Bytes of a spec path, at most.
export inline constexpr std::size_t max_path_bytes = 256;
/// Answers in one `answered`, at most (one for each comment of a batch).
export inline constexpr std::size_t max_answers = 64;
/// Bytes of one answer's text, at most.
export inline constexpr std::size_t max_answer_bytes = 1'024;
/// Bytes of an encoded call input, at most.
export inline constexpr std::size_t max_input_bytes = 196'608;
/// The largest revision number a call may name.
export inline constexpr std::int64_t max_revision = 1'000;

/// The canonical (minified) input schema of `centurion.store-document@1`. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The canonical schema of the `store.document` grant limits.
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

/// The closed grant limits of `store.document`: the repository whose worktree may be read, as `workspace.changes` holds it.
export using limits = workspace_changes::limits;

/// Validates grant limits: exactly `repository`, checked as `workspace.changes` checks it.
/// @param limits_json The grant's limits object.
/// @return The limits, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string>;

/// The operations of the capability.
export enum class operation : std::uint8_t {
  version, ///< Read the spec file and record it, with its answers, as a version.
  batch,   ///< Return a stored comment batch of the caller's run.
};

/// One answer to one comment, as the revise stage gives it.
export struct answer {
  std::string id_;      ///< The comment's id: 1 to 32 characters of `[a-z0-9._-]`.
  std::string verdict_; ///< `applied`, `declined` or `answered`.
  std::string text_;    ///< The answer, 1 to 1,024 bytes of UTF-8.
};

/// The batch and the answers that produced a version.
export struct answered {
  std::string         batch_id_; ///< Sixty-four lowercase hex digits.
  std::vector<answer> answers_;  ///< One to 64 answers.
};

/// A validated call input.
export struct call {
  operation               operation_{operation::version}; ///< Which operation.
  std::string             path_;                          ///< Version: the spec path, relative to the worktree.
  std::int64_t            revision_{0};                   ///< Version: the number of the version, from 1.
  std::optional<answered> answered_;                      ///< Version: what produced the version, when anything did.
  std::string             batch_id_;                      ///< Batch: the batch's id, 64 lowercase hex digits.
};

/// Validates one call's input, closed and strict: `{"op":"version","path":P,"revision":N[,"answered":{...}]}` or
/// `{"op":"batch","batch_id":ID}`. A path is 1 to 256 bytes of UTF-8 without a control character, relative, with no empty, `.`,
/// `..` or `.git` segment (in any case) and no backslash. A revision is 1 to 1,000. `answered` is `{batch_id, answers}`: a
/// 64-digit lowercase hex id and 1 to 64 answers, each `{id, verdict, text}` with the id unique.
/// @param input_json The activity's input object.
/// @return The call, or a fixed reason.
export [[nodiscard]] auto validate_input(std::string_view input_json) -> std::expected<call, std::string>;

/// The number of lines of @p text: its line feeds, plus one when it ends in anything else. The empty text has none.
/// @param text The spec text.
/// @return The line count.
export [[nodiscard]] auto count_lines(std::string_view text) -> std::uint64_t;

/// The result of a call that ends in a named error: `{"error":"<code>"}`. The codes are `no_worktree`, `git_failed`,
/// `spec_unreadable`, `spec_too_large`, `store_unavailable`, `record_conflict` and `batch_missing`.
/// @param code The code.
/// @return The result JSON.
export [[nodiscard]] auto error_json(std::string_view code) -> std::string;

/// A spec file as read: its bytes and the blob id the repository would give them.
export struct spec_text {
  std::string   path_;  ///< The path as the call named it.
  std::string   blob_;  ///< The git object id of the bytes, in the repository's object format.
  std::string   text_;  ///< The bytes: UTF-8, no NUL, at most 64 KiB.
  std::uint64_t lines_; ///< The line count of `text_`.
};

/// Reads one spec file. It blocks until git has finished, so the capability calls it on its own thread. A missing worktree
/// is `no_worktree`; a worktree that is not a work tree of the granted repository, a git that fails, a cancellation and a
/// passed deadline are `git_failed`; an unreadable file is `spec_unreadable`; a file over 64 KiB is `spec_too_large`. It
/// never throws and never writes in the worktree, its index or the repository.
/// @param where The worktree, the repository and the bounds.
/// @param input A validated `version` call.
/// @return The file, or the code of the error.
export [[nodiscard]] auto read(workspace_changes::request const& where, call const& input)
    -> std::expected<spec_text, std::string_view>;

/// The result of a `version` call: `{run_id, revision, path, blob, bytes, lines, text, created}`. The run id is the root
/// run's, so the workflow can name the run to a person. A result that would pass 64 KiB once encoded is
/// `{"error":"spec_too_large"}`.
/// @param run_id The root run's identifier.
/// @param revision The version's number.
/// @param file The file as read.
/// @param created Whether the version was newly stored; false when the identical version was already there.
/// @return The result JSON, at most 65,536 bytes.
export [[nodiscard]] auto version_json(std::string_view run_id, std::int64_t revision, spec_text const& file, bool created)
    -> std::string;

} // namespace centurion::capabilities::spec_annotations
