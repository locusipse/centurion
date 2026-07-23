module centurion.daemon;

import :endpoint;
import std;

namespace centurion::daemon {

auto container_bind_opt_in() -> bool {
  const char* value = std::getenv("CENTURION_CONTAINER_BIND");
  return value != nullptr && std::string_view(value) == "1";
}

} // namespace centurion::daemon
