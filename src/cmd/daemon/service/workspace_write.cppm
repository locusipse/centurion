/**
 * @file
 * @brief Defines the daemon-owned conditional workspace mutation primitive.
 *
 * The module extends ADR-0020's contained traversal with ADR-0040's `conditional_mutation`: it
 * validates a leaf through per-hop no-follow handle-relative opens, proves the preimage digest,
 * and lands the new content by temp-file-and-rename against the already-open parent handle.
 * @see centurion.daemon.workspace_read
 * @see centurion.store
 */
export module centurion.daemon.workspace_write;

import centurion.daemon.workspace_read;
import centurion.store;
import std;

namespace centurion::daemon {

/**
 * @brief Stable redacted classification for a daemon-owned workspace mutation failure.
 *
 * Every value names the rule that refused, not merely that something refused. That distinction is
 * the point: a containment test asserting only "the write failed" passes just as well when the
 * write failed because the fixture never built the trap it meant to defeat.
 *
 * Exactly one value is not a refusal. @ref workspace_write_failure_class::durability_unproven
 * reports a mutation that already happened, and it is called out here rather than left for a reader
 * to infer, because the whole reason it exists is that no other value in this enum can say it.
 */
export enum class workspace_write_failure_class {
  invalid_path,      /**< The path was absolute, malformed, or contained a `..` component. */
  path_too_long,     /**< The canonical path exceeded the frozen ceiling. */
  root_unavailable,  /**< No usable root handle or a degenerate frozen limit. */
  not_found,         /**< A replacement's target, or a traversed directory, does not exist. */
  already_exists,    /**< A creation's target is present, so its preimage of absence does not hold. */
  permission_denied, /**< The filesystem refused the open or the write. */
  symlink_rejected,  /**< A traversed component or the leaf itself is a symbolic link. */
  not_regular,       /**< The leaf is a directory, device, socket, or other non-regular file. */
  multiply_linked,   /**< The leaf's inode carries more than one directory entry. */
  preimage_conflict, /**< The target's current digest is not the expected preimage. */
  content_not_utf8,  /**< The new content is not well-formed UTF-8, which ADR-0040 excludes. */
  content_too_large, /**< The new content, or the preimage that must be digested, exceeds the frozen ceiling. */
  io_failure,        /**< A read, write, or rename failed before the mutation became visible. */
  result_too_large,  /**< The canonical result exceeded the frozen result ceiling. */
  /**
   * @brief The rename succeeded but flushing the directory did not, so the mutation is visible and
   *        its survival of power loss is unproven.
   *
   * This is the only classification that can follow a successful rename, and the only one that does
   * not mean "no effect". The new content **is** published: it is in the page cache, the next read
   * through this same traversal returns it, and treating this as an unattempted mutation would
   * contradict the caller's own next read. The window is not removable — a directory cannot be
   * flushed before the rename that must be made durable, and renaming back would be racy and worse
   * — so it is named rather than hidden.
   */
  durability_unproven,
};

/**
 * @brief Return the stable wire/log spelling of a redacted workspace-mutation failure.
 * @param value Failure classification.
 * @return Stable lower-case identifier containing no request or filesystem data.
 */
export auto workspace_write_failure_name(workspace_write_failure_class value) noexcept -> std::string_view;

/** @brief Redacted workspace-mutation failure safe for durable status and diagnostics. */
export struct workspace_write_failure {
  workspace_write_failure_class classification_; /**< Stable failure class without path or content data. */
};

/** @brief Raw daemon-side request for one conditional whole-file mutation. */
export struct workspace_write_request {
  std::string                         path_;            /**< Untrusted UTF-8 relative path to normalize beneath the root. */
  store::workspace_mutation_operation operation_{};     /**< Replacement gated on a digest, or creation gated on absence. */
  std::optional<std::string>          expected_sha256_; /**< Expected preimage digest; empty only for creation. */
  std::string                         content_;         /**< New whole-file UTF-8 content. */
};

/** @brief Canonical result of one landed conditional mutation. */
export struct workspace_write_result {
  std::string                normalized_path_;  /**< Canonical relative path used for handle-relative opening. */
  bool                       created_;          /**< Whether the mutation created the directory entry rather than replacing it. */
  std::optional<std::string> preimage_sha256_;  /**< Proven preimage digest; empty for a creation. */
  std::string                postimage_sha256_; /**< Digest of the exact bytes landed. */
  std::uint64_t              bytes_written_;    /**< Number of content bytes landed. */
  std::string                canonical_json_;   /**< Exact bounded JSON ready for single-assignment persistence. */
};

/**
 * @brief A validated mutation holding the open parent directory handle it will land against.
 *
 * This type exists to make ADR-0040's ordering unrepresentable in the wrong sequence. A plan is
 * produced by @ref workspace_file_writer::plan, which performs every check and computes both
 * digests; the caller then records the durable evidence row those digests populate; only then does
 * @ref workspace_file_writer::commit land the bytes. Because the plan owns the parent directory
 * handle rather than a pathname, nothing between validation and the rename re-resolves a name, so a
 * component swapped in that window cannot redirect the write.
 */
export class workspace_write_plan {
  workspace_descriptor _parent;
  std::string          _leaf;
  // The complete canonical result, including its serialized form, is settled here rather than after
  // the rename. Every input to it — path, operation, both digests, byte count — is known before a
  // byte is staged, so every reason to refuse is available while refusing is still free. A refusal
  // raised after the rename would report failure for a mutation whose postimage is already durable,
  // and the evidence row the caller records between the two phases would then be resolved against a
  // filesystem state that contradicts the outcome the caller was handed.
  workspace_write_result              _result;
  store::workspace_mutation_operation _operation{};
  std::string                         _content;
  unsigned int                        _mode{};

  friend class workspace_file_writer;

  workspace_write_plan(workspace_descriptor parent, std::string leaf, workspace_write_result result,
                       store::workspace_mutation_operation operation, std::string content, unsigned int mode);

public:
  /** @brief Canonical relative path this plan will land against. @return Normalized path. */
  [[nodiscard]] auto normalized_path() const noexcept -> const std::string&;

  /** @brief Mutation surface this plan was validated under. @return Operation. */
  [[nodiscard]] auto operation() const noexcept -> store::workspace_mutation_operation;

  /** @brief Proven digest of the target's current bytes. @return Digest, empty for a creation. */
  [[nodiscard]] auto preimage_sha256() const noexcept -> const std::optional<std::string>&;

  /** @brief Digest of the exact bytes this plan will land. @return Postimage digest. */
  [[nodiscard]] auto postimage_sha256() const noexcept -> const std::string&;

  /**
   * @brief Report ADR-0040's benign case: the intended content already equals the current content.
   *
   * Such a mutation is a legitimate success whose observable effect is empty, not a conflict and
   * not an error. It is also the single case separating "exactly-once observable effect" from
   * "exactly-once execution", because an interrupted instance of it is undecidable by construction.
   * @return Whether the preimage and postimage digests are equal.
   */
  [[nodiscard]] auto content_unchanged() const noexcept -> bool;

  /** @brief Report whether the plan still owns a usable parent handle. @return Whether it may be committed. */
  [[nodiscard]] auto valid() const noexcept -> bool;
};

/**
 * @brief Move-only daemon-owned writer retaining one already-open workspace root descriptor.
 *
 * The writer holds its own root handle rather than borrowing the reader's, so a mutation cannot
 * outlive the authority its root was opened under.
 */
export class workspace_file_writer {
  int _root_descriptor{-1};

  explicit workspace_file_writer(int root_descriptor) noexcept;

public:
  /** @brief Close the retained root descriptor. */
  ~workspace_file_writer();

  /** @brief Move ownership of a retained root descriptor. @param other Writer to consume. */
  workspace_file_writer(workspace_file_writer&& other) noexcept;

  /** @brief Replace this writer's retained root descriptor. @param other Writer to consume. @return This writer. */
  auto operator=(workspace_file_writer&& other) noexcept -> workspace_file_writer&;

  workspace_file_writer(const workspace_file_writer&)                    = delete;
  auto operator=(const workspace_file_writer&) -> workspace_file_writer& = delete;

  /**
   * @brief Open and retain an exact registered workspace root without following a root symlink.
   * @param root Canonical daemon-visible registered-root path.
   * @return Writer bound to the opened directory inode, or a redacted failure.
   */
  static auto open_root(const std::filesystem::path& root) -> std::expected<workspace_file_writer, workspace_write_failure>;

  /**
   * @brief Validate one mutation and retain the parent handle it will land against.
   *
   * Traverses per hop with no-follow opens, refuses a non-regular or multiply-linked leaf, digests
   * the preimage, and proves it against the expected digest. Nothing is written.
   * @param request Untrusted relative path, operation, expected preimage, and new content.
   * @param limits Frozen durable tool limits for the owning agent session.
   * @return Validated plan whose digests the caller must record before committing, or a redacted failure.
   */
  [[nodiscard]] auto plan(const workspace_write_request& request, const store::workspace_read_tool_limits& limits) const
      -> std::expected<workspace_write_plan, workspace_write_failure>;

  /**
   * @brief Land a validated plan by temp-file-and-rename against its retained parent handle.
   *
   * Creates the temporary file in the same directory handle, writes the content, flushes it,
   * renames it over the leaf, and flushes the directory. The rename replaces the directory entry
   * rather than writing through an existing inode, so any other link to the old inode is untouched.
   *
   * **Effect contract.** Every failure this returns is unconditionally *no effect* — the target is
   * untouched and the staged temporary has been removed — with exactly one exception:
   * @ref workspace_write_failure_class::durability_unproven, which follows a rename that already
   * succeeded. On that value the mutation **is** visible to the next read and must never be treated
   * as unattempted; a caller recording durable evidence must record the postimage, not report that
   * nothing happened. Every other value may be branched on as no-effect without re-reading.
   *
   * A crash absorbs this distinction on its own: recovery re-reads the target and compares digests,
   * so `durability_unproven` resolves as `postimage_proved_complete` or
   * `preimage_proved_unattempted` correctly either way. It is the live, no-crash caller that needs
   * the distinction, because nothing re-reads between this return and the answer it hands back.
   * @param plan Validated plan, consumed by this call.
   * @return Canonical result, or a redacted failure.
   */
  [[nodiscard]] auto commit(workspace_write_plan plan) const -> std::expected<workspace_write_result, workspace_write_failure>;
};

} // namespace centurion::daemon
