/// @file
/// @brief Entry point of `centurion`. Everything worth testing is in the application module.
import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.host;
import centurion.process.install;

/// Builds Centurion's activity registry, adds the agent activity, and the command tree, and runs the command @p argv selects.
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
  if (auto added = centurion::host::add_agent_activity(**extensions); !added) {
    std::cerr << "error: " << added.error().message() << '\n';
    return 1;
  }
  // Delivery chain piece d (ADR-0089): `centurion.workspace@1`, the read-only snapshot of a run's worktree.
  if (auto added = centurion::host::add_workspace_activity(**extensions); !added) {
    std::cerr << "error: " << added.error().message() << '\n';
    return 1;
  }
  auto options = centurion::host::runtime_options(centurion::cmd::centurion::defaults.database_file_, *extensions);
  {
    // Delivery chain piece b (ADR-0087): `process.exec`, `clock` and `centurion.check@1`, added to what the options hold.
    if (auto installed = centurion::process::install(**extensions, options); !installed) {
      std::cerr << "error: " << installed.error().message() << '\n';
      return 1;
    }
  }
  auto application = centurion::cmd::centurion::make_application(options);
  if (!application) {
    std::cerr << "error: " << application.error() << '\n';
    return 1;
  }
  return application->run(std::span<char const* const>(argv, static_cast<std::size_t>(argc)), std::cout, std::cerr);
}
