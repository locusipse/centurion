/**
 * @file
 * @brief The command policy: which commands a consumer may run, frozen and digested.
 *
 * A consumer that ships no C++ — Planar, by its decision 1075 — cannot
 * register activities of its own, so the commands it needs become ENTRIES in
 * this policy and the stock `command.exec` activity runs them. That makes this
 * file the allowlist for the largest grant the daemon makes, and its shape
 * follows from that:
 *
 *  - **Closed.** An unknown key is refused, never ignored. A policy that
 *    quietly dropped a misspelled `arguments` key would run the command
 *    without the verb path its author intended.
 *  - **Absolute, or resolved beside centuriond.** `PATH` is never consulted,
 *    matching ADR-0058: what runs must not depend on the daemon's environment.
 *  - **The leading argv is fixed by the entry.** A caller supplies arguments
 *    AFTER the verb path and can never replace it, so an entry for
 *    `planar task show` cannot be turned into `planar task delete`.
 *  - **The effect class comes from the real enum**, so a policy author cannot
 *    invent a safety class the runtime does not implement.
 *
 * Validation happens at host start, before anything runs. A malformed entry
 * fails startup BY NAME rather than being dropped — the posture ADR-0055 took
 * for a malformed bundle, for the same reason: a silently smaller allowlist
 * looks like a permission puzzle at the call site, hours later.
 *
 * @see centurion.exec
 */
export module centurion.exec:policy;

import std;

namespace centurion::exec {

/** @brief Safety class of a policy entry, mirroring the store's `activity_effect`. */
export enum class policy_effect : std::uint8_t {
  pure,         /**< No external effect; always safe to execute again. */
  idempotent,   /**< Repetition is safe under the activity idempotency key. */
  reconcilable, /**< Ambiguous execution requires a type-specific reconciler. */
  at_most_once, /**< Ambiguous execution must not be repeated automatically. */
  unsafe,       /**< Execution has no safe automatic recovery contract. */
};

/** @brief One command a consumer is permitted to run. */
export struct policy_entry {
  /** @brief Entry name, which is what an execution records as its policy lineage. */
  std::string name_;
  /**
   * @brief The binary, absolute or a bare name resolved beside centuriond.
   *
   * A bare name is resolved against the daemon's own directory, never against
   * `PATH`: it lets a consumer name a sibling tool without hard-coding an
   * install prefix, while keeping what runs independent of the environment.
   */
  std::string binary_;
  /**
   * @brief The fixed leading argv — the verb path — that every invocation gets.
   *
   * A caller's arguments follow these and can never replace them.
   */
  std::vector<std::string> verb_;
  /** @brief Safety class, drawn from the real enum rather than invented. */
  policy_effect effect_{policy_effect::unsafe};
  /** @brief Whether the workspace root becomes the child's working directory. */
  bool workspace_cwd_{};
};

/** @brief A validated policy, with the digest of its canonical form. */
export struct command_policy {
  /** @brief Entries, ordered by name so the canonical form is stable. */
  std::vector<policy_entry> entries_;
  /** @brief Canonical JSON serialization, which is what the digest covers. */
  std::string canonical_json_;
  /** @brief Lowercase SHA-256 of `canonical_json_`. */
  std::string digest_;
};

/** @brief Why a policy was refused. */
export struct policy_error {
  /** @brief The entry at fault, empty when the failure is about the document. */
  std::string entry_name_;
  /** @brief What was wrong, in terms a policy author can act on. */
  std::string message_;
};

/**
 * @brief Parse and validate a command policy document.
 * @param document JSON text, as a consumer ships it.
 * @return The validated policy, or the FIRST refusal.
 *
 * Refuses rather than repairs. Every rule here exists because its absence
 * would let a policy mean something other than what its author wrote:
 * an unknown key, a relative binary, an empty verb path, a duplicate entry
 * name, an effect class that is not one of the five.
 */
export [[nodiscard]] auto parse_command_policy(std::string_view document) -> std::expected<command_policy, policy_error>;

/**
 * @brief Resolve an entry's binary to the path that will actually be executed.
 * @param entry Validated entry.
 * @param daemon_directory Directory holding centuriond, for a bare name.
 * @return The absolute path, or why it could not be resolved.
 *
 * Separate from parsing because the daemon's own location is a runtime fact,
 * and a policy must be parseable — and diffable — without it.
 */
export [[nodiscard]] auto resolve_binary(const policy_entry& entry, const std::filesystem::path& daemon_directory)
    -> std::expected<std::filesystem::path, policy_error>;

/**
 * @brief Find one entry by name.
 * @param policy Validated policy.
 * @param name Entry name.
 * @return The entry, or nothing when the policy does not grant it.
 */
export [[nodiscard]] auto find_entry(const command_policy& policy, std::string_view name) -> const policy_entry*;

/** @brief The stored spelling of an effect class. */
export [[nodiscard]] auto policy_effect_name(policy_effect effect) noexcept -> std::string_view;

} // namespace centurion::exec
