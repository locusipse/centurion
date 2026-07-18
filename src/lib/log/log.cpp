module;

#include <spdlog/spdlog.h>

module centurion.log;

import std;

namespace centurion::log {

auto emit(level severity, std::string_view message) -> void {
  switch (severity) {
  case level::info:
    spdlog::info("{}", message);
    return;
  case level::warn:
    spdlog::warn("{}", message);
    return;
  case level::error:
    spdlog::error("{}", message);
    return;
  }
  std::unreachable();
}

} // namespace centurion::log
