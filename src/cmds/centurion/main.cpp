/// @file
/// @brief Entry point of `centurion`. Everything worth testing is in the application module.
import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.host;

/// Builds Centurion's activity registry and the command tree, and runs the command @p argv selects.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The command's exit code (the engine's docs/cli.md).
auto main(int argc, char** argv) -> int {
  // The activities' attempts run on this executor; declared first, so it outlives every runtime a command opens.
  auto executor   = centurion::engine::async::thread_executor{};
  auto extensions = centurion::host::make_extensions(executor);
  if (!extensions) {
    std::cerr << "error: " << extensions.error().message() << '\n';
    return 1;
  }
  auto application = centurion::cmd::centurion::make_application(
      centurion::host::runtime_options(centurion::cmd::centurion::defaults.database_file_, std::move(*extensions)));
  if (!application) {
    std::cerr << "error: " << application.error() << '\n';
    return 1;
  }
  return application->run(std::span<char const* const>(argv, static_cast<std::size_t>(argc)), std::cout, std::cerr);
}
