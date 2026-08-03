/**
 * @file
 * @brief Defines the small runtime metadata surface for `centurion.v1`.
 *
 * Tests and startup checks use this module to verify the package and linked schema set while generated Protobuf types
 * remain isolated behind their established C++ integration boundary.
 * @see protocol_bridge.cpp
 */
export module centurion.protocol;

import std;

namespace centurion::protocol {

/**
 * @brief The versioned Protobuf API package compiled into this binary.
 * @return Static package name owned by the generated schema.
 */
export auto api_package() noexcept -> std::string_view;

/**
 * @brief Names of the Protobuf source files compiled into the v1 schema.
 * @return Static file names in stable compatibility order; additions append.
 */
export auto schema_files() noexcept -> std::array<std::string_view, 11>;

} // namespace centurion::protocol
