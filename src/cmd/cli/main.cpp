/**
 * @file
 * @brief Provides the `centurion` executable entry point.
 *
 * Process arguments are passed directly to `centurion.cli`, which owns parsing, transport selection, interactive
 * execution, diagnostics, and exit semantics.
 * @see centurion.cli
 */
#include <csignal>

import centurion.cli;

auto main(int argc, char** argv) -> int {
  // The CLI writes to a daemon that may close first; on Linux that raises
  // SIGPIPE, which would kill the CLI instead of surfacing an error it can
  // report. Process signals belong to the executable, as in centuriond.
  ::signal(SIGPIPE, SIG_IGN);
  return centurion::cli::run(argc, argv);
}
