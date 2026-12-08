/// @file
/// @brief Starts the trusted session workflow and serves its once-only native activity.
export module centurion.host.session_run;

import centurion.engine.capability;
import centurion.engine.store;
import std;

namespace centurion::host::session_run {

/// The principal of the private, host-owned session runtime.
export inline constexpr auto principal_name = "centurion.session";

/// The caller supplies host-controlled source, bundles, grant limits, and capability implementation.
export struct request {
  std::filesystem::path                           database_; ///< New database path in a private directory.
  std::string                                     source_;   ///< Frozen root Lua workflow supplied by the native entry point.
  std::string                                     input_json_{"{}"};  ///< Root input passed separately from the source.
  std::string                                     limits_json_{"{}"}; ///< Bounds of the only granted capability, session.run.
  std::shared_ptr<engine::capability::capability> implementation_; ///< The already configured session.run v1 profile dispatcher.
  std::chrono::milliseconds                       timeout_{120'000}; ///< Bound of the root workflow wait.
  std::optional<std::filesystem::path>            bundles_{};        ///< Directory of trusted child bundles, when needed.
  unsigned                                        concurrency_{2};   ///< Native activity slots for this fixture.
  std::optional<std::filesystem::path>            query_socket_{};   ///< Optional read-only endpoint for the lifetime of the run.
};

/// Runs a host-controlled workflow on a new private runtime serving centurion.session_run@1.
/// @param invocation A new database and the source, bundle and grant configuration from the native entry point.
/// @return The settled workflow, or a reason completion could not be established. The database is retained for inspection.
export auto run(request const& invocation) -> std::expected<engine::store::workflow_run, std::string>;

} // namespace centurion::host::session_run
