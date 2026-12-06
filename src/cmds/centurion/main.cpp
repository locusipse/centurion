/// @file
/// @brief Entry point of `centurion`. Everything worth testing is in the application module.
import std;
import centurion.cmd.centurion.application;

/// Builds the command tree and runs the command @p argv selects.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The command's exit code.
auto main(int argc, char** argv) -> int {
  auto application = centurion::cmd::centurion::make_application();
  if (!application) {
    std::cerr << "error: " << application.error() << '\n';
    return 1;
  }
  return application->run(std::span<char const* const>(argv, static_cast<std::size_t>(argc)), std::cout, std::cerr);
}
