/// @file
/// @brief The `git.publish` capability behind `centurion.publish-prepare@1` and `centurion.publish@1`: it prepares what a
/// workflow asks to publish, and, once a person approved the gate that shows it, pushes the approved head and opens a draft
/// pull request.
///
/// `prepare` reads the granted repository and the base on the remote, checks the branch, the title and the body, and records a
/// publication in Centurion's store together with the block of text the host rendered from it. The workflow's gate must hold
/// that block byte for byte, so the person reads what is published. `publish` reads the store alone for its permission: the
/// publication and the gate belong to the calling root run, the gate shows the publication and a person approved it under the
/// action `publish`. Only then does it push the head commit that the publication names to a branch that does not exist yet
/// (never a force push) and create a draft pull request, or find the one an earlier attempt created.
///
/// Git runs against a temporary bare repository that borrows the repository's objects, so the repository's own configuration,
/// hooks and remotes are never read at push time. Git and `gh` run from the grant's absolute paths with an explicit
/// environment that carries no token.
export module centurion.capabilities.git_publish;

import std;
import centurion.capability;
import centurion.engine.capability;

namespace centurion::capabilities::git_publish {

/// The capability a bundle is granted to call `centurion.publish-prepare@1` and `centurion.publish@1`.
export inline constexpr std::string_view capability_name = "git.publish";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "git.publish/git-gh@1";

/// The most commits a publication may hold.
export inline constexpr std::size_t max_commits = 64;
/// The most changed paths a publication lists.
export inline constexpr std::size_t max_paths = 64;
/// The most bytes of one listed path.
export inline constexpr std::size_t max_path_bytes = 100;

/// The canonical (minified) input schema of the capability. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The canonical schema of the grant limits.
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

/// The closed grant limits: where the work is read, where it goes, and what may be said.
export struct limits {
  std::string   repository_;      ///< Absolute path of the repository whose branch is published.
  std::string   remote_url_;      ///< The GitHub address pushed to; it must name `owner_`/`name_` on github.com.
  std::string   owner_;           ///< The GitHub owner.
  std::string   name_;            ///< The GitHub repository.
  std::string   base_;            ///< The branch a pull request is opened against.
  std::string   branch_prefix_;   ///< What every pushed branch's name starts with; ends with `/`.
  std::string   git_;             ///< Absolute path of `git`.
  std::string   gh_;              ///< Absolute path of `gh`.
  std::uint32_t max_title_bytes_; ///< The most bytes of a title, 1 to 256.
  std::uint32_t max_body_bytes_;  ///< The most bytes of a body, 1 to 16384.
};

/// Validates the grant limits: exactly the keys of `limits`, with `draft` true, absolute programs and a remote that names the
/// granted GitHub repository.
/// @param limits_json The grant's limits object.
/// @return The limits, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string>;

/// Why a text may not be published: a NUL, a control character other than a line feed or a tab, a bidirectional control or an
/// `@` that GitHub would read as a mention.
/// @param text The title or the body.
/// @return The code (`text_invalid` or `mention_in_text`), or none when the text is fine.
export [[nodiscard]] auto text_refusal(std::string_view text) -> std::optional<std::string_view>;

/// What a gate shows of a publication.
export struct block_input {
  std::string_view              owner_;   ///< The GitHub owner.
  std::string_view              repo_;    ///< The GitHub repository.
  std::string_view              base_;    ///< The base branch.
  std::string_view              branch_;  ///< The branch.
  std::string_view              head_;    ///< The head commit.
  std::size_t                   commits_; ///< The number of commits since the merge base.
  std::vector<std::string_view> paths_;   ///< Every changed path.
  std::string_view              title_;   ///< The title.
  std::string_view              body_;    ///< The body.
};

/// Renders the block of text a gate holds for a publication: the repository, the base, the branch, the head, the number of
/// commits, every changed path, the title, and the body quoted line by line with `| ` (a blank line is `|`).
/// @param shown What the block states.
/// @return The block.
export [[nodiscard]] auto render_block(block_input const& shown) -> std::string;

/// What the tests watch. Production code passes none.
export struct probe {
  std::atomic<std::int64_t> pushes_{0};  ///< Pushes started.
  std::atomic<std::int64_t> creates_{0}; ///< Pull request creations started.
};

/// Where the capability reads the store and what it reports to a test.
export struct options {
  /// The store's file. Empty disables the store: a call fails `store_unavailable`.
  std::optional<std::filesystem::path> file_;
  /// The engine database this host serves, as `store::identity_of` names it.
  std::string identity_;
  /// A probe, shared with the test that made it; null in production.
  std::shared_ptr<probe> probe_;
};

/// Builds the `git.publish` v1 capability. It is admitted for installed bundles only and defaults to `run_again`: a retried
/// call reads the remote and GitHub again and does only what is still missing.
/// @param settings The store's file and the test probe.
/// @return The capability.
export [[nodiscard]] auto make(options settings = {}) -> std::shared_ptr<capability::declared_capability>;

} // namespace centurion::capabilities::git_publish
