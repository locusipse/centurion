/// @file
/// @brief Entry point of `centurion`. Everything worth testing is in the application module.
import std;
import centurion.cmd.centurion.application;
import centurion.daemon;
import centurion.engine.telemetry;
import centurion.host.telemetry;

/// Composes Centurion for the database the command line selects (the composition `centuriond` shares, ADR-0100) and runs the
/// command @p argv selects.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The command's exit code (the engine's docs/cli.md).
auto main(int argc, char** argv) -> int {
  auto const arguments = std::span<char const* const>(argv, static_cast<std::size_t>(argc));
  // Centurion's store sits beside the engine database the command line selects (ADR-0093 section 3). The runtime options are
  // built before the command line is parsed, so the database is resolved here by the engine's rule, and a test checks that
  // the two agree. `serve` migrates the store before it takes the lock (ADR-0100 section 2); every other command opens the
  // store as it needs.
  // Telemetry (ADR-0105 section 1): exported only when OTEL_EXPORTER_OTLP_ENDPOINT names a loopback collector, or a remote
  // one with CENTURION_OTLP_ALLOW_REMOTE=1; a refused endpoint is reported once on stderr and nothing is sent. Installed first,
  // so the store's open and migration are logged too, and kept until the command returns.
  auto const telemetry = centurion::host::telemetry::install(centurion::engine::telemetry::process_environment(),
                                                             centurion::host::telemetry::command_service,
                                                             centurion::host::telemetry::stderr_logs::centurion_warn);
  auto const database  = centurion::cmd::centurion::select_database(arguments);
  if (!database) {
    std::cerr << "error: " << database.error() << '\n';
    return 1;
  }
  auto composed = centurion::daemon::compose(*database);
  if (!composed) {
    std::cerr << "error: " << composed.error() << '\n';
    return 1;
  }
  auto application = centurion::cmd::centurion::make_application(composed->options_);
  if (!application) {
    std::cerr << "error: " << application.error() << '\n';
    return 1;
  }
  return centurion::cmd::centurion::run_command_line(*application, arguments, std::cout, std::cerr);
}
