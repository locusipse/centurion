module;

// Third-party libraries that aren't modularized are included in the global
// module fragment, ahead of the module declaration.
#include <spdlog/spdlog.h>

#include <simdjson.h>

export module centurion.daemon;

import std;
import centurion.engine;

export namespace centurion::daemon {

/**
 * @brief Daemon entry point.
 * @param argc Argument count, as received by `main`.
 * @param argv Argument vector, as received by `main`.
 * @return Process exit code.
 */
auto run(int argc, char** argv) -> int {
  const std::span args(argv, static_cast<std::size_t>(argc));
  spdlog::info("centuriond starting ({} arg(s); spdlog {}.{}.{}, simdjson {})", args.size(), SPDLOG_VER_MAJOR,
               SPDLOG_VER_MINOR, SPDLOG_VER_PATCH, SIMDJSON_VERSION);
  return 0;
}

}  // namespace centurion::daemon
