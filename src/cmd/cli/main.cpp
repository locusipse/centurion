/**
 * @file
 * @brief Provides the `centurion` executable entry point.
 *
 * Process arguments are passed directly to `centurion.cli`, which owns parsing, transport selection, interactive
 * execution, diagnostics, and exit semantics.
 * @see centurion.cli
 */
import centurion.cli;

auto main(int argc, char** argv) -> int {
  return centurion::cli::run(argc, argv);
}
