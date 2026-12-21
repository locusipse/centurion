/// @file
/// @brief Controlled Colours activities in isolated vendor guests.
export module centurion.host.colours_live;

import std;
import centurion.capability;
import centurion.engine.store;
import centurion.capabilities.live_terminal;
import centurion.host.colours_session;
import centurion.host.session_run;
import centurion.capabilities.session_profile;

namespace centurion::host::colours_live {

/// Native clients currently served by the attested Colours launcher.
export enum class client {
  claude_print,      ///< Claude's headless print profile.
  codex_exec,        ///< Codex headless execution.
  codex_interactive, ///< Codex interactive terminal.
};

/// The operator selects only a local socket, the intact guest's full ID and a new evidence directory.
export struct request {
  std::filesystem::path                                  socket_;            ///< Unix socket of the local Docker service.
  std::string                                            guest_;             ///< Complete ID of the prepared guest.
  std::filesystem::path                                  directory_;         ///< New host-owned evidence directory.
  std::shared_ptr<capabilities::live_terminal::registry> terminals_{};       ///< Optional authorized host live registry.
  client                                                 client_{};          ///< Select the fixed vendor and mode.
  std::optional<std::array<std::string, 2>>              parallel_guests_{}; ///< Count and green guest IDs after the red guest.
  bool                                                   all_tasks_{};       ///< Run all three frozen tasks in a Codex profile.
  capabilities::session_profile::fixture_revision        fixture_revision_{
      capabilities::session_profile::fixture_revision::legacy}; ///< Fixed host-selected file contract.
};

/// Runs the selected Colours acceptance in its dedicated guest.
/// @param invocation The local guest and evidence binding.
/// @return The settled run, or a fixed message if the host could not establish it.
export auto run(request const& invocation) -> std::expected<engine::store::workflow_run, std::string>;

/// The `session.run` capabilities this module serves a session workflow with: the one for a single guest, and the one for
/// three. Nothing is verified or started; it is how a test walks what the module declares.
/// @param invocation The guest binding the capabilities are built for.
/// @return The capabilities, each declared.
export [[nodiscard]] auto capabilities(request const& invocation)
    -> std::vector<std::shared_ptr<capability::declared_capability>>;

/// Operator-reviewed input and monetary estimate for one authored live invocation.
export struct reviewed_launch {
  session_run::submission   candidate_;            ///< Reviewed candidate bytes.
  std::string               worker_;               ///< Bundle permitted to request session work.
  colours_session::scenario variant_;              ///< Ordered or parallel fixture.
  std::string               submission_sha256_;    ///< SHA-256 of the reviewed package.
  std::string               submission_json_;      ///< Exact reviewed package bytes to retain.
  std::uint64_t             estimated_cost_cents_; ///< Operator-provided estimate in USD cents.
  std::uint64_t             approved_cost_cents_;  ///< Operator's approved estimate ceiling in USD cents.
};

/// Runs a reviewed authored Colours workflow in attested Codex guests.
/// @param invocation Local socket, guest IDs, evidence directory and optional terminal feed.
/// @param review Reviewed submission and operator budget.
/// @return The settled run, or the reason it could not be admitted or completed.
export auto run_reviewed(request const& invocation, reviewed_launch review)
    -> std::expected<engine::store::workflow_run, std::string>;

} // namespace centurion::host::colours_live
