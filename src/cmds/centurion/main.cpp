/// @file
/// @brief Entry point of `centurion`. Everything worth testing is in the application module.
import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.host;
import centurion.host.agent_run;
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
  // Delivery chain piece e (ADR-0093): `centurion.store@1`, which records a plan revision in Centurion's own store.
  if (auto added = centurion::host::add_store_activity(**extensions); !added) {
    std::cerr << "error: " << added.error().message() << '\n';
    return 1;
  }
  // Delivery chain piece e (ADR-0094 section 2): `centurion.store-read@1`, which reads what the CLI recorded for a run.
  if (auto added = centurion::host::add_store_read_activity(**extensions); !added) {
    std::cerr << "error: " << added.error().message() << '\n';
    return 1;
  }
  // Delivery chain piece f (ADR-0092): `centurion.store-document@1`, which records a spec version in Centurion's store and reads
  // a comment batch from it.
  if (auto added = centurion::host::add_store_document_activity(**extensions); !added) {
    std::cerr << "error: " << added.error().message() << '\n';
    return 1;
  }
  // One set of agent settings serves `agent.run`, `workspace.changes` and the root-run worktree of `process.exec`, so the
  // three name one directory (ADR-0091 section 1).
  auto const agent = centurion::host::agent_run::options{};
  // Centurion's store sits beside the engine database the command line selects (ADR-0093 section 3). The runtime options are
  // built before the command line is parsed, so the database is resolved here by the engine's rule, and a test checks that
  // the two agree.
  auto const database =
      centurion::cmd::centurion::resolve_database(std::span<char const* const>(argv, static_cast<std::size_t>(argc)));
  auto const argument_list = std::span<char const* const>(argv, static_cast<std::size_t>(argc));
  // A process that serves the database brings the store to this version before it takes the lock, so a CLI writer, which may
  // not migrate under a daemon, finds a current store (ADR-0094 section 0). Every other command opens the store as it needs.
  if (centurion::cmd::centurion::command_word(argument_list) == "serve") {
    if (auto prepared = centurion::host::migrate_store(database); !prepared) {
      std::cerr << "error: " << prepared.error() << '\n';
      return 2;
    }
  }
  auto options = centurion::host::runtime_options(database, *extensions, agent);
  {
    // Delivery chain piece b (ADR-0087): `process.exec`, `clock` and `centurion.check@1`, added to what the options hold.
    // These options are the base of every command that evaluates runs: a local start, `serve` and a continuation.
    auto installed =
        centurion::process::install(**extensions, options, {.worktree_for_root_run_ = centurion::host::worktree_resolver(agent)});
    if (!installed) {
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
