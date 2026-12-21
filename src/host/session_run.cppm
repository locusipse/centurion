/// @file
/// @brief Starts the trusted session workflow and serves its once-only native activity.
export module centurion.host.session_run;

import centurion.capability;
import centurion.engine.capability;
import centurion.engine.store;
import centurion.capabilities.session_replay;
import std;

namespace centurion::host::session_run {

/// The principal of the private, host-owned session runtime.
export inline constexpr auto principal_name = "centurion.session";

/// An approved one-use session dispatch, matched against the frozen definition and canonical request.
export struct dispatch_slot {
  std::string source_sha256_; ///< Digest of the workflow entry performing this dispatch.
  std::string input_sha256_;  ///< Digest of the canonical host-approved activity request.
};

/// The caller supplies host-controlled source, bundles, grant limits, and capability implementation.
export struct request {
  std::filesystem::path                            database_; ///< New database path in a private directory.
  std::string                                      source_;   ///< Frozen root Lua workflow supplied by the native entry point.
  std::string                                      input_json_{"{}"};  ///< Root input passed separately from the source.
  std::string                                      limits_json_{"{}"}; ///< Bounds of the only granted capability, session.run.
  std::shared_ptr<capability::declared_capability> implementation_; ///< The already configured session.run v1 profile dispatcher.
  std::chrono::milliseconds                        timeout_{120'000}; ///< Bound of the root workflow wait.
  std::optional<std::filesystem::path>             bundles_{};        ///< Directory of trusted child bundles, when needed.
  unsigned                                         concurrency_{2};   ///< Native activity slots for this fixture.
  std::optional<std::filesystem::path>             query_socket_{}; ///< Optional read-only endpoint for the lifetime of the run.
  std::optional<std::vector<dispatch_slot>>
      dispatch_slots_{}; ///< Approved slots for a scoped run. Empty option selects the built-in path.
};

/// Runs a host-controlled workflow on a new private runtime serving centurion.session_run@1.
/// @param invocation A new database and the source, bundle and grant configuration from the native entry point.
/// @return The settled workflow, or a reason completion could not be established. The database is retained for inspection.
export auto run(request const& invocation) -> std::expected<engine::store::workflow_run, std::string>;

/// The two files that make up one module-free workflow bundle.
export struct bundle_source {
  std::string manifest_; ///< Exact bundle.json bytes.
  std::string entry_;    ///< Exact main.lua bytes.
};

/// Candidate bytes handed to the private replay validation path.
export struct submission {
  std::string                root_name_;        ///< Explicit installed root name.
  std::uint64_t              root_version_;     ///< Explicit installed root version.
  std::vector<bundle_source> bundles_;          ///< The root and all approved child bundles.
  std::string                spec_;             ///< Exact spec attachment.
  std::string                acceptance_;       ///< Exact acceptance-check attachment.
  std::string                input_json_{"{}"}; ///< Frozen root input.
};

/// The host's approval and replay configuration for one preflight execution.
export struct preflight_request {
  std::filesystem::path      database_;                       ///< New database path for replay evidence.
  std::string                approved_sha256_;                ///< Digest of the candidate checked by the approving caller.
  std::string                limits_json_;                    ///< Host-owned session limits.
  std::vector<dispatch_slot> slots_;                          ///< Host-owned session dispatch slots.
  std::vector<capabilities::session_replay::record> records_; ///< Approved, effect-free replay responses.
  std::chrono::milliseconds                         timeout_{120'000}; ///< Bound of this preflight wait.
  unsigned                                          concurrency_{3};   ///< Host's available replay slots.
};

/// Hashes the root selection, bundle bytes, attachments and input of a bounded submission.
/// @param candidate Exact candidate bytes in the supplied bundle order.
/// @return The digest to review, or a validation error.
export auto submission_digest(submission const& candidate) -> std::expected<std::string, std::string>;

/// Runs frozen bundles against replay responses only.
/// @param candidate Exact candidate bytes to validate and run.
/// @param invocation Host-approved digest, slots, limits and responses.
/// @return The settled replay result or a refusal. The caller grades the result against acceptance checks.
export auto preflight(submission const& candidate, preflight_request invocation)
    -> std::expected<engine::store::workflow_run, std::string>;

/// Run the exact approved bundle bytes through a native dispatcher after the owning fixture's gate.
/// @param candidate Frozen candidate, including its host-supplied input.
/// @param approved_sha256 Candidate digest established by the fixture's checked replays.
/// @param invocation Host-owned database, dispatcher, limits and one-use slots.
/// @return The settled run on the private session runtime, or a refusal.
export auto run_admitted(submission const& candidate, std::string_view approved_sha256, request const& invocation)
    -> std::expected<engine::store::workflow_run, std::string>;

} // namespace centurion::host::session_run
