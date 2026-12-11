/// @file
/// @brief Entry point of `centuriond` (ADR-0100). Everything worth testing is in `centurion.daemon`.
import std;
import centurion.daemon;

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
  // The runtime options are built before the command line is parsed, so the database is resolved here by the engine's rule.
  auto composed = centurion::daemon::compose(centurion::daemon::resolve_database(arguments));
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
