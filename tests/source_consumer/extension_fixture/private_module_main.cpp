/**
 * @file
 * @brief A consumer that reaches for command-application-private policy; this build must fail.
 *
 * `centurion.daemon.config` owns the stock daemon's command-line policy, configuration-directory
 * discovery, and listener credential resolution -- exactly the concerns ADR-0042 keeps at the executable
 * edge and out of the library boundary. It lives in `src/cmd/daemon/`, so a consumer that disabled both
 * stock command applications has no target providing it and cannot import it.
 *
 * The scenario driving this fixture asserts the failure, so a change that pulled command-application
 * policy down into the library graph would be caught by this build starting to succeed.
 * @see tests/source_consumer/run_extension_consumer.cmake
 */
import centurion.daemon.config;
import std;

auto main(int argc, char** argv) -> int {
  // `load_invocation` is the command edge itself: argv parsing, directory
  // discovery, and listener credential resolution. Naming a symbol that really
  // exists keeps the failure this fixture asserts a module-resolution failure
  // rather than an unresolved-name one -- the scenario matches the diagnostic
  // on the dotted module name, which only the former produces.
  return centurion::daemon::config_policy::load_invocation(argc, argv).has_value() ? 0 : 1;
}
