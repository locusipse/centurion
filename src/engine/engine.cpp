module centurion.engine;

import std;
import centurion.error;

namespace centurion {

auto engine::initialize() -> std::expected<void, error> {
  return {};
}

auto engine::shutdown() -> std::expected<void, error> {
  return {};
}

} // namespace centurion
