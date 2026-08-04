/**
 * @file
 * @brief Defines the validated startup configuration surface for workspace tooling.
 *
 * The module owns the workspace-tool configuration entries layered into the daemon schema, their GAP-011
 * startup-only/reloadable/snapshotted classification, the typed projection consumed by daemon composition, an
 * as-yet-uncalled reload gate expressing that classification, and the bounded redacted rendering of a
 * configuration failure.
 * @see centurion.daemon.config
 * @see centurion.store
 */
export module centurion.daemon.workspace_tool_config;

import centurion.store;
import etc.config;
import std;

// The workspace-tool half of the daemon's configuration policy, split out of
// `centurion.daemon.config` so it can be linked — and therefore tested —
// independently of the `centuriond` entry point. It declares configuration and
// nothing else: no capability is advertised, no tool is registered, and no
// model-facing authority is granted or widened here. Its first consumer is
// `centurion::service::workspace_capability_probe`, which reads
// `enabled_` as the configuration axis of capability *advertisement* — what the
// daemon tells a client it is offering. Authority remains where it already was:
// the durable owner grant and the frozen per-turn snapshot.

namespace centurion::daemon::config_policy {

namespace ecfg = etc::config;

/**
 * @brief GAP-011 reload classification every workspace-tool setting declares.
 *
 * GAP-011 requires each setting to state whether it is startup-only, hot
 * reloadable, or snapshotted per run/activity. This milestone only declares the
 * classification as data. The daemon has no reload path — `docs/gap-analysis.md`
 * records that under GAP-011 — so @ref validate_workspace_tool_reload enforces
 * nothing today: it has no production caller and is exercised only by tests. It
 * is an unwired seam, kept so the rule is expressed and tested before a reload
 * path exists.
 *
 * That seam has no scheduled owner. No bullet in the M1–M5 controlled-coding-
 * authority roadmap delivers a configuration reload path; the bullet that owns
 * this module, [slug: parse-workspace-tool-config], is scoped to the startup
 * surface and its classification only. A reload path remains unscheduled
 * GAP-011 work, and the gate should be deleted rather than left standing if that
 * work is never planned.
 */
export enum class reload_class {
  startup_only, /**< Only a controlled daemon restart may change the value. */
  reloadable,   /**< A re-resolved value takes effect immediately. */
  snapshotted,  /**< A re-resolved value binds at the next admission and never rebinds a frozen turn. */
};

/**
 * @brief Compiled ceilings every configured workspace-read limit is bounded by.
 *
 * The store admits a definition or snapshot only when each limit is positive
 * and at or below its compiled default (`valid_tool_limits`). Declaring the
 * same rule as schema validators makes an out-of-range value fail startup
 * instead of being rejected later, when the diagnostic is far from its cause.
 */
export inline constexpr store::workspace_read_tool_limits workspace_read_ceilings{};

// Accepts a positive integer at or below one compiled ceiling. A variable
// template so each entry names its own bound while the validator stays a plain
// function pointer, usable during constant evaluation.
template <std::uint64_t ceiling>
constexpr auto at_most = [](const ecfg::value& candidate) -> bool {
  const auto configured = std::get<std::int64_t>(candidate);
  return configured >= 1 && static_cast<std::uint64_t>(configured) <= ceiling;
};

/** @brief Number of workspace-tool entries contributed to the daemon schema. */
export inline constexpr std::size_t workspace_tool_entry_count = 8;

/**
 * @brief Workspace-tool entries layered into the daemon's built-in defaults tier.
 *
 * Keys are dotted so the documented `~/.centurion/config` file addresses them
 * as nested objects and the derived `CENTURION_WORKSPACE_TOOLS_*` variables
 * name the same settings. `workspace.tools.enabled` defaults to `false`, and
 * that default is what keeps a stock daemon advertising no workspace tool: it
 * is the configuration axis of capability advertisement and nothing more.
 * Setting it `true` makes the daemon advertise `workspace.read_file.v1` and
 * `filesystem.workspace.read` when their runtime is operational; it does not
 * grant, widen, or revoke any model authority, and `false` does not disable the
 * read-tool runtime that already exists — that runtime remains gated per turn by
 * the durable owner grant and the frozen snapshot.
 */
export inline constexpr std::array<ecfg::entry, workspace_tool_entry_count> workspace_tool_entries{
    ecfg::entry{.key_         = "workspace.tools.enabled",
                .default_     = ecfg::value{false},
                .description_ = "opt-in for advertising the workspace tool surface; grants no authority"},
    ecfg::entry{.key_         = "workspace.tools.read.max_path_bytes",
                .default_     = ecfg::value{static_cast<std::int64_t>(workspace_read_ceilings.maximum_path_bytes_)},
                .description_ = "canonical relative-path byte ceiling",
                .validator_   = at_most<workspace_read_ceilings.maximum_path_bytes_>},
    ecfg::entry{.key_         = "workspace.tools.read.max_read_bytes",
                .default_     = ecfg::value{static_cast<std::int64_t>(workspace_read_ceilings.maximum_read_bytes_)},
                .description_ = "bytes returned by one read",
                .validator_   = at_most<workspace_read_ceilings.maximum_read_bytes_>},
    ecfg::entry{.key_         = "workspace.tools.read.max_result_bytes",
                .default_     = ecfg::value{static_cast<std::int64_t>(workspace_read_ceilings.maximum_result_bytes_)},
                .description_ = "serialized canonical-result ceiling",
                .validator_   = at_most<workspace_read_ceilings.maximum_result_bytes_>},
    ecfg::entry{.key_     = "workspace.tools.read.max_sequential_calls_per_turn",
                .default_ = ecfg::value{static_cast<std::int64_t>(workspace_read_ceilings.maximum_sequential_calls_per_turn_)},
                .description_ = "sequential tool calls admitted per turn",
                .validator_   = at_most<workspace_read_ceilings.maximum_sequential_calls_per_turn_>},
    ecfg::entry{.key_         = "workspace.tools.read.max_continuations_per_turn",
                .default_     = ecfg::value{static_cast<std::int64_t>(workspace_read_ceilings.maximum_continuations_per_turn_)},
                .description_ = "model continuations admitted per turn",
                .validator_   = at_most<workspace_read_ceilings.maximum_continuations_per_turn_>},
    ecfg::entry{.key_         = "workspace.tools.read.deadline_ms",
                .default_     = ecfg::value{static_cast<std::int64_t>(workspace_read_ceilings.read_deadline_.count())},
                .description_ = "filesystem read deadline in milliseconds",
                .validator_   = at_most<static_cast<std::uint64_t>(workspace_read_ceilings.read_deadline_.count())>},
    ecfg::entry{.key_         = "workspace.tools.read.blocking_queue_admission_ms",
                .default_     = ecfg::value{static_cast<std::int64_t>(workspace_read_ceilings.blocking_queue_admission_.count())},
                .description_ = "blocking-pool admission deadline in milliseconds",
                .validator_   = at_most<static_cast<std::uint64_t>(workspace_read_ceilings.blocking_queue_admission_.count())>},
};

/** @brief Effective workspace-tool configuration frozen for one daemon invocation. */
export struct workspace_tool_settings {
  bool enabled_{false}; /**< Opt-in for advertising the workspace tool surface; grants no authority. */
  store::workspace_read_tool_limits read_limits_{}; /**< Configured read ceilings, never above the compiled defaults. */

  /** @brief Compare every effective setting. @return Whether both the opt-in flag and every ceiling match. */
  auto operator==(const workspace_tool_settings&) const -> bool = default;
};

/** @brief One declared workspace-tool key, its reload classification, and its change predicate. */
export struct workspace_tool_key {
  std::string_view key_;   /**< Dotted configuration key exactly as declared in the schema. */
  reload_class     class_; /**< GAP-011 classification governing when a new value may bind. */
  bool (*unchanged_)(const workspace_tool_settings&,
                     const workspace_tool_settings&); /**< Whether the key's value is equal in two resolutions. */
};

/**
 * @brief Declared classification of every workspace-tool key.
 *
 * `workspace.tools.enabled` is startup-only because the opt-in is meant to be
 * decided once, before anything can observe it. Every ceiling is snapshotted:
 * the store freezes limits into a tool definition and into each admitted agent
 * snapshot, so a re-resolved ceiling can only bind at the next admission and
 * can never rebind a turn already frozen.
 */
export inline constexpr std::array<workspace_tool_key, workspace_tool_entry_count> workspace_tool_classification{
    workspace_tool_key{
        .key_       = "workspace.tools.enabled",
        .class_     = reload_class::startup_only,
        .unchanged_ = [](const workspace_tool_settings& frozen,
                         const workspace_tool_settings& candidate) { return frozen.enabled_ == candidate.enabled_; }},
    workspace_tool_key{.key_   = "workspace.tools.read.max_path_bytes",
                       .class_ = reload_class::snapshotted,
                       .unchanged_ =
                           [](const workspace_tool_settings& frozen, const workspace_tool_settings& candidate) {
                             return frozen.read_limits_.maximum_path_bytes_ == candidate.read_limits_.maximum_path_bytes_;
                           }},
    workspace_tool_key{.key_   = "workspace.tools.read.max_read_bytes",
                       .class_ = reload_class::snapshotted,
                       .unchanged_ =
                           [](const workspace_tool_settings& frozen, const workspace_tool_settings& candidate) {
                             return frozen.read_limits_.maximum_read_bytes_ == candidate.read_limits_.maximum_read_bytes_;
                           }},
    workspace_tool_key{.key_   = "workspace.tools.read.max_result_bytes",
                       .class_ = reload_class::snapshotted,
                       .unchanged_ =
                           [](const workspace_tool_settings& frozen, const workspace_tool_settings& candidate) {
                             return frozen.read_limits_.maximum_result_bytes_ == candidate.read_limits_.maximum_result_bytes_;
                           }},
    workspace_tool_key{.key_   = "workspace.tools.read.max_sequential_calls_per_turn",
                       .class_ = reload_class::snapshotted,
                       .unchanged_ =
                           [](const workspace_tool_settings& frozen, const workspace_tool_settings& candidate) {
                             return frozen.read_limits_.maximum_sequential_calls_per_turn_ ==
                                    candidate.read_limits_.maximum_sequential_calls_per_turn_;
                           }},
    workspace_tool_key{.key_   = "workspace.tools.read.max_continuations_per_turn",
                       .class_ = reload_class::snapshotted,
                       .unchanged_ =
                           [](const workspace_tool_settings& frozen, const workspace_tool_settings& candidate) {
                             return frozen.read_limits_.maximum_continuations_per_turn_ ==
                                    candidate.read_limits_.maximum_continuations_per_turn_;
                           }},
    workspace_tool_key{.key_   = "workspace.tools.read.deadline_ms",
                       .class_ = reload_class::snapshotted,
                       .unchanged_ =
                           [](const workspace_tool_settings& frozen, const workspace_tool_settings& candidate) {
                             return frozen.read_limits_.read_deadline_ == candidate.read_limits_.read_deadline_;
                           }},
    workspace_tool_key{.key_   = "workspace.tools.read.blocking_queue_admission_ms",
                       .class_ = reload_class::snapshotted,
                       .unchanged_ =
                           [](const workspace_tool_settings& frozen, const workspace_tool_settings& candidate) {
                             return frozen.read_limits_.blocking_queue_admission_ ==
                                    candidate.read_limits_.blocking_queue_admission_;
                           }},
};

/**
 * @brief Look up the declared reload classification of one configuration key.
 * @param key Dotted configuration key.
 * @return The declared classification, or `std::nullopt` when the key is not a workspace-tool key.
 */
export [[nodiscard]] constexpr auto classify_workspace_tool_key(std::string_view key) -> std::optional<reload_class> {
  for (const workspace_tool_key& declared : workspace_tool_classification) {
    if (declared.key_ == key) {
      return declared.class_;
    }
  }
  return std::nullopt;
}

// Every declared entry has exactly one classification, and vice versa, so no
// key can acquire a value without also declaring when that value may change.
static_assert([] {
  for (const ecfg::entry& declared : workspace_tool_entries) {
    if (!classify_workspace_tool_key(declared.key_)) {
      return false;
    }
  }
  return true;
}());

/**
 * @brief Project the frozen effective configuration into typed workspace-tool settings.
 *
 * Total by construction: every key is present in the schema, every value has
 * already passed its validator, and each ceiling is at or below its compiled
 * default, so the result is always a settings value the store will accept.
 *
 * @tparam source_schema Frozen daemon schema; must contain @ref workspace_tool_entries.
 * @param effective Frozen effective configuration produced by the tiered builder.
 * @return Typed workspace-tool settings for one invocation.
 */
export template <const auto& source_schema>
[[nodiscard]] auto workspace_tool_settings_from(const ecfg::view<source_schema>& effective) -> workspace_tool_settings {
  const auto milliseconds = [](std::int64_t configured) { return std::chrono::milliseconds{configured}; };
  return workspace_tool_settings{
      .enabled_     = effective.template get<"workspace.tools.enabled">(),
      .read_limits_ = store::workspace_read_tool_limits{
          .maximum_path_bytes_   = static_cast<std::uint64_t>(effective.template get<"workspace.tools.read.max_path_bytes">()),
          .maximum_read_bytes_   = static_cast<std::uint64_t>(effective.template get<"workspace.tools.read.max_read_bytes">()),
          .maximum_result_bytes_ = static_cast<std::uint64_t>(effective.template get<"workspace.tools.read.max_result_bytes">()),
          .maximum_sequential_calls_per_turn_ =
              static_cast<std::uint64_t>(effective.template get<"workspace.tools.read.max_sequential_calls_per_turn">()),
          .maximum_continuations_per_turn_ =
              static_cast<std::uint64_t>(effective.template get<"workspace.tools.read.max_continuations_per_turn">()),
          .read_deadline_            = milliseconds(effective.template get<"workspace.tools.read.deadline_ms">()),
          .blocking_queue_admission_ = milliseconds(effective.template get<"workspace.tools.read.blocking_queue_admission_ms">()),
      }};
}

/**
 * @brief Express the reload classification as a check on a re-resolved configuration.
 *
 * Unwired: the daemon has no reload path, so nothing in production calls this
 * and no configuration change is currently gated by it. See the @ref
 * reload_class notes for why the seam exists and that it has no scheduled owner.
 *
 * A startup-only key that differs from the frozen invocation fails closed: the
 * candidate is refused whole rather than partially adopted. Snapshotted and
 * reloadable differences are admitted, since a snapshotted value binds at the
 * next admission and can never rebind a frozen turn. The diagnostic names only
 * declared configuration keys, so it carries no host path, file content, or
 * configured value.
 *
 * @param frozen Settings frozen at daemon startup.
 * @param candidate Re-resolved settings offered as a reload.
 * @return Success when no startup-only key changed, otherwise a bounded redacted refusal.
 */
export [[nodiscard]] auto validate_workspace_tool_reload(const workspace_tool_settings& frozen,
                                                         const workspace_tool_settings& candidate)
    -> std::expected<void, std::string> {
  std::string offending;
  for (const workspace_tool_key& declared : workspace_tool_classification) {
    if (declared.class_ != reload_class::startup_only || declared.unchanged_(frozen, candidate)) {
      continue;
    }
    if (!offending.empty()) {
      offending.append(", ");
    }
    offending.append(declared.key_);
  }
  if (offending.empty()) {
    return {};
  }
  return std::unexpected(std::format("refusing reload: startup-only configuration changed ({})", offending));
}

/** @brief Byte ceiling on a redacted configuration diagnostic. */
export inline constexpr std::size_t maximum_configuration_diagnostic_bytes = 160;

/**
 * @brief Render a configuration failure as a bounded, redacted diagnostic.
 *
 * Nothing is copied out of the underlying message. The rendering is assembled
 * from the failure's classification plus, at most, one declared configuration
 * key that the message names verbatim — so an absolute host path, a
 * configuration file's contents, an unknown key an attacker chose, and a
 * rejected value can never reach a log, a terminal, or telemetry through this
 * path. An unattributable failure degrades to its classification alone.
 *
 * @param failure Classified configuration failure from the tiered loader.
 * @param declared_keys Keys declared by the daemon schema; the only text that may be echoed.
 * @return Diagnostic of at most @ref maximum_configuration_diagnostic_bytes bytes.
 */
export [[nodiscard]] auto redact_configuration_diagnostic(const ecfg::error&                failure,
                                                          std::span<const std::string_view> declared_keys) -> std::string {
  const std::string_view reason = failure.code() == ecfg::error_code::io
                                      ? std::string_view{"a configuration source could not be read"}
                                      : std::string_view{"a configuration value failed schema validation"};

  // Attribution is exact-match only: a declared key counts as named when the
  // message quotes it in full. The longest match wins so a key that is another
  // key's prefix cannot be misreported.
  std::string_view attributed;
  for (const std::string_view declared : declared_keys) {
    if (failure.message().find(std::format("\"{}\"", declared)) == std::string_view::npos) {
      continue;
    }
    if (declared.size() > attributed.size()) {
      attributed = declared;
    }
  }

  auto diagnostic = attributed.empty() ? std::format("configuration is invalid: {}", reason)
                                       : std::format("configuration key \"{}\" is invalid: {}", attributed, reason);
  if (diagnostic.size() > maximum_configuration_diagnostic_bytes) {
    diagnostic.resize(maximum_configuration_diagnostic_bytes);
  }
  return diagnostic;
}

} // namespace centurion::daemon::config_policy
