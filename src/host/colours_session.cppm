/// @file
/// @brief The frozen Colours workflow and its four session profile identities.
export module centurion.host.colours_session;

import std;
import centurion.capability;
import centurion.engine.capability;
import centurion.engine.store;
import centurion.host.live_terminal;
import centurion.host.session_run;
import centurion.host.session_profile;

namespace centurion::host::colours_session {

/// The four named Colours acceptance profiles.
export enum class profile {
  codex_interactive,  ///< The Codex terminal interface.
  claude_interactive, ///< The Claude Code terminal interface.
  codex_exec,         ///< Codex in exec mode.
  claude_print,       ///< Claude Code in print mode.
};

/// Runs the frozen Colours workflow in a new private directory, using a native session capability.
/// @param directory New absolute directory for workflow evidence and the private database.
/// @param selected The fixed vendor and mode.
/// @param implementation The host's configured session.run capability.
/// @param terminals Optional private registry to expose for the lifetime of the run.
/// @param three_way Use the independent red, count and green fan-out.
/// @param first_task_only Run only the first fixed worker for live qualification.
/// @return The settled run, or why the host could not establish a result.
export [[nodiscard]] auto run(std::filesystem::path const& directory, profile selected,
                              std::shared_ptr<capability::declared_capability> implementation,
                              std::shared_ptr<live_terminal::registry> terminals = {}, bool first_task_only = false,
                              bool three_way = false) -> std::expected<engine::store::workflow_run, std::string>;

/// The independent fixture lanes or the ordered red and blue lane.
export enum class scenario { ordered, parallel };

/// Evidence from the positive and negative replay cases.
export struct preflight_report {
  std::string candidate_sha256_; ///< Digest of the installed bundle inventory and fixture input.
  std::string positive_run_id_;  ///< The successful replay run.
  std::string negative_run_id_;  ///< The run that rejected a failed session receipt.
};

/// Run and grade the two Colours preflight cases with host-owned replay records.
/// @param directory New absolute directory for both replay databases.
/// @param candidate Reviewed workflow bundles, root and attachments.
/// @param worker The named bundle approved to call the session activity.
/// @param variant Which fixed Colours task set to use.
/// @param selected The reviewed Codex profile to exercise without vendor contact.
/// @return The two replay run IDs, or why the bundle did not pass.
export auto preflight(std::filesystem::path const& directory, session_run::submission candidate, std::string_view worker,
                      scenario variant, profile selected = profile::codex_interactive)
    -> std::expected<preflight_report, std::string>;

/// The fixture's native dispatch setup. Called only after the reviewed replay evidence is retained.
export using launch_factory =
    std::function<std::expected<std::shared_ptr<capability::declared_capability>, std::string>(preflight_report const&)>;

/// Run approved authored Colours bundles after the positive and negative cases pass on the selected profile.
/// @param directory New absolute directory for replay and live evidence.
/// @param candidate Reviewed bundles and attachments.
/// @param worker The frozen worker allowed to use session slots.
/// @param variant Ordered or parallel Colours.
/// @param selected The host-selected profile used for both replay and live sessions.
/// @param launch Factory for the native dispatcher. The caller handles the operator's live approval and guest scope.
/// @param terminals Optional authorized read-only terminal registry.
/// @param revision Host-owned file and prompt contract for preflight and dispatch.
/// @return The settled private run, or a refusal without launching sessions when preflight fails.
export auto run_after_preflight(std::filesystem::path const& directory, session_run::submission candidate,
                                std::string_view worker, scenario variant, profile selected, launch_factory const& launch,
                                std::shared_ptr<live_terminal::registry> terminals = {},
                                session_profile::fixture_revision        revision  = session_profile::fixture_revision::legacy)
    -> std::expected<engine::store::workflow_run, std::string>;

} // namespace centurion::host::colours_session
