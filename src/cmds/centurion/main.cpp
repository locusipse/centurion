/// @file
/// @brief Entry point of `centurion`. Everything worth testing is in the application module.
import std;
import centurion.cmd.centurion.application;
import centurion.daemon;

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
  auto composed = centurion::daemon::compose(centurion::cmd::centurion::resolve_database(arguments));
  if (!composed) {
    std::cerr << "error: " << composed.error() << '\n';
    return 1;
  }
  auto application = centurion::cmd::centurion::make_application(composed->options_);
  if (!application) {
    std::cerr << "error: " << application.error() << '\n';
    return 1;
  }
  return application->run(arguments, std::cout, std::cerr);
}
