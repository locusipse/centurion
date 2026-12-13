/// @file
/// @brief Entry point of `centuriond` (ADR-0100). Everything worth testing is in `centurion.daemon`.
import std;
import centurion.daemon;
import centurion.engine.telemetry;
import centurion.host.telemetry;

/// Composes Centurion for the database the command line selects and runs `serve`, or the command @p argv selects.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The command's exit code (the engine's docs/cli.md).
auto main(int argc, char** argv) -> int {
  auto const words    = centurion::daemon::serve_arguments(std::span<char const* const>(argv, static_cast<std::size_t>(argc)));
  auto       pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  auto const arguments = std::span<char const* const>(pointers);
  // The runtime options are built before the command line is parsed, so the database is resolved here by the engine's rule, over
  // the home's `config.toml` (ADR-0114). Telemetry (ADR-0105 section 1): exported only when OTEL_EXPORTER_OTLP_ENDPOINT names a
  // loopback collector, or a remote one with CENTURION_OTLP_ALLOW_REMOTE=1; a refused endpoint is reported once on stderr and
  // nothing is sent. Installed first, so the store's open and migration are logged too, and kept until the command returns.
  auto const telemetry = centurion::host::telemetry::install(centurion::engine::telemetry::process_environment(),
                                                             centurion::host::telemetry::daemon_service,
                                                             centurion::host::telemetry::stderr_logs::all);
  auto const database  = centurion::daemon::select_database(arguments);
  if (!database) {
    std::cerr << "error: " << database.error() << '\n';
    return 1;
  }
  auto composed = centurion::daemon::compose(*database);
  if (!composed) {
    std::cerr << "error: " << composed.error() << '\n';
    return 1;
  }
  auto application = centurion::daemon::make_application(composed->options_);
  if (!application) {
    std::cerr << "error: " << application.error() << '\n';
    return 1;
  }
  return application->run(arguments, std::cout, std::cerr);
}
