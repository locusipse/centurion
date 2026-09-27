/**
 * @file
 * @brief The stock `command.exec` activity: run a policy-allowlisted command.
 *
 * A consumer that ships no C++ — Planar, by its decision 1075 — cannot
 * register activities of its own. Its `cli`, `ctx` and `git` families become
 * entries in a command policy (`centurion.exec:policy`), and this activity is
 * what runs them. It is the bridge between a consumer's declared allowlist and
 * the supervisor that ADR-0058 fixed.
 *
 * **The effect class is never caller-chosen.** Two descriptors are registered
 * from one implementation — `command.exec.read`, contracted `idempotent`, and
 * `command.exec.write`, contracted `reconcilable` — and an entry may only run
 * under a descriptor whose contract is at least as strict as the entry's own
 * declaration. A caller picks which descriptor to invoke, but cannot thereby
 * make a `reconcilable` command look safe to repeat.
 *
 * What this module does NOT do is decide anything about containment. The
 * refusals, ceilings, closed environment, process group, transcript and
 * telemetry all belong to `centurion.exec`; this one resolves an entry, builds
 * the request it describes, and turns the outcome into a durable result.
 *
 * @see centurion.exec
 */
export module centurion.command_exec;

import centurion.activity;
import centurion.extension;
import centurion.async;
import centurion.exec;
import centurion.store;
import std;

export namespace centurion::command_exec {

/** @brief Which stock descriptor an invocation arrived through. */
enum class descriptor_kind : std::uint8_t {
  /** @brief `command.exec.read`, contracted `idempotent`. */
  read,
  /** @brief `command.exec.write`, contracted `reconcilable`. */
  write,
};

/**
 * @brief The contract versions the stock descriptors are published at.
 *
 * `1` names the workspace by `workspace_root`, a path, and takes no lease.
 * `2` names it by `workspace`, a registered workspace id resolved as the
 * run's owner, and takes the workspace lease (decision 1155, task 6937).
 * Both stay registered: a workflow pinned to v1 keeps working unchanged.
 */
inline constexpr std::uint32_t latest_contract_version = 2;

/** @brief The activity type name one descriptor registers under. */
[[nodiscard]] auto descriptor_type(descriptor_kind kind) noexcept -> std::string_view;

/** @brief The effect contract one descriptor promises. */
[[nodiscard]] auto descriptor_effect(descriptor_kind kind) noexcept -> store::activity_effect;

/**
 * @brief Whether an entry may run under a descriptor's contract.
 * @param descriptor Contract the handler promises.
 * @param entry Effect the policy entry declares.
 * @return Whether the contract is at least as strict as the declaration.
 *
 * The rule is one-directional on purpose. A `reconcilable` entry run under an
 * `idempotent` contract would tell the runtime that repeating it is safe, and
 * the runtime would then retry a command whose repetition needs a reconciler.
 * The reverse — an `idempotent` entry under a `reconcilable` contract — only
 * gives up automatic retries, which costs throughput rather than correctness.
 *
 * `at_most_once` and `unsafe` entries are admitted by NEITHER descriptor: the
 * stock activity implements no recovery contract for them, and pretending
 * otherwise is exactly the mistake this function exists to prevent.
 */
[[nodiscard]] auto admits(descriptor_kind descriptor, exec::policy_effect entry) noexcept -> bool;

/** @brief What one invocation asks for, parsed from the activity's input. */
struct invocation {
  /** @brief Policy entry name. The entry supplies the binary and verb path. */
  std::string entry_name_;
  /** @brief Arguments appended AFTER the entry's verb path; never replacing it. */
  std::vector<std::string> arguments_;
  /** @brief Workspace root, used as the cwd when the entry asks for it. */
  std::optional<std::filesystem::path> workspace_root_;
  /** @brief v2: a registered workspace id, resolved as the run's owner and leased. */
  std::optional<std::string> workspace_id_{};
};

/** @brief Everything the handler needs that is not the activity's own input. */
struct handler_settings {
  /** @brief The validated policy, as projected at host start. */
  exec::command_policy policy_;
  /** @brief Directory holding centuriond, for an entry naming a bare binary. */
  std::filesystem::path daemon_directory_;
  /** @brief How long a command may run before its group is ended. */
  std::chrono::milliseconds deadline_{std::chrono::seconds{120}};
  /** @brief Bytes retained per stream. */
  std::size_t output_limit_{1U << 20U};
  /**
   * @brief Where to record each launch in the execution ledger (task 6937).
   *
   * When set, every launch leaves a `command_executions` row: policy lineage,
   * argument digest, exit status, byte counts. Absent, launches run
   * unrecorded, as a handler composed without a database must.
   */
  std::optional<store::options> ledger_{};
  /** @brief Digest of the projected `command.exec` policy revision the ledger rows name. */
  std::string policy_digest_{};
};

/**
 * @brief Parse one invocation from an activity's input JSON.
 * @param input_json Canonical activity input.
 * @return The invocation, or a redacted reason it was refused.
 *
 * Closed, like the policy itself: an unknown key is refused rather than
 * ignored, so a misspelled `arguments` cannot silently run a command with none.
 * Version 1 accepts `workspace_root`; version 2 accepts `workspace` instead.
 */
[[nodiscard]] auto parse_invocation(std::string_view input_json, std::uint32_t version = 1)
    -> std::expected<invocation, std::string>;

/**
 * @brief Build the supervisor request one invocation describes.
 * @param descriptor Contract the invocation arrived through.
 * @param settings Policy and host facts.
 * @param request What the caller asked for.
 * @return The request to supervise, or a redacted refusal.
 *
 * Exposed separately from the handler so the translation — entry lookup,
 * contract check, argv assembly, cwd choice — is testable without running a
 * process or a coroutine.
 */
[[nodiscard]] auto build_request(descriptor_kind descriptor, const handler_settings& settings, const invocation& request)
    -> std::expected<exec::command_request, std::string>;

/**
 * @brief Render a finished command as the activity's result JSON.
 * @param outcome What the supervisor observed.
 * @return Canonical JSON carrying exit status, bounded UTF-8 output, and timing.
 *
 * The output is encoded through `centurion.exec:encoding`, so the result can
 * always satisfy `result_json`'s `json_valid` CHECK however the command
 * behaved, and carries the per-stream encoding marker that says whether the
 * text is faithful or repaired.
 */
[[nodiscard]] auto result_json(const exec::command_outcome& outcome) -> std::string;

/**
 * @brief The frozen extension descriptor for one stock kind.
 * @param kind Which descriptor.
 * @return Its contract identity, schema digests, effect and concurrency policy.
 *
 * Registered in the EXTENSION registry rather than only the activity registry,
 * because that is what the Lua contract resolver consults
 * (`lua::make_contract_resolver` looks up `registry::find_descriptor`). A
 * descriptor present only in the activity registry is dispatchable but
 * invisible to a workflow: the resolver refuses it as an unknown contract,
 * and with no resolver composed the effect falls back to the placeholder
 * `pure` — which is precisely the caller-chosen effect these two descriptors
 * exist to prevent.
 */
[[nodiscard]] auto descriptor(descriptor_kind kind, std::uint32_t version = 1) -> extension::activity_descriptor;

/**
 * @brief The per-attempt handler factory for one stock descriptor.
 * @param kind Which descriptor.
 * @param settings Policy and host facts, shared by every attempt.
 * @return A factory the extension registry binds to an executor.
 */
[[nodiscard]] auto extension_factory(descriptor_kind kind, handler_settings settings, std::uint32_t version = 1)
    -> extension::activity_factory;

/**
 * @brief The activity registration for one stock descriptor.
 * @param kind Which descriptor.
 * @param settings Policy and host facts, copied into the handler.
 * @return A registration ready for `activity_registry::register_activity`.
 *
 * Both descriptors are built from the SAME implementation. That is the point:
 * the effect contract differs, the code does not, so the two cannot drift into
 * behaving differently for the same entry.
 */
[[nodiscard]] auto registration(descriptor_kind kind, handler_settings settings, std::uint32_t version = 1)
    -> activity::activity_registration;

} // namespace centurion::command_exec
