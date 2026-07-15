module;

extern "C" auto centurion_protocol_api_package() noexcept -> const char*;
extern "C" auto centurion_protocol_schema_file(unsigned index) noexcept -> const char*;

module centurion.protocol;

import std;

namespace centurion::protocol {

auto api_package() noexcept -> std::string_view {
  return centurion_protocol_api_package();
}

auto schema_files() noexcept -> std::array<std::string_view, 7> {
  return {
      centurion_protocol_schema_file(0), centurion_protocol_schema_file(1), centurion_protocol_schema_file(2),
      centurion_protocol_schema_file(3), centurion_protocol_schema_file(4), centurion_protocol_schema_file(5),
      centurion_protocol_schema_file(6),
  };
}

} // namespace centurion::protocol
