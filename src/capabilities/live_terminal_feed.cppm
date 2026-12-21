/// @file
/// @brief Read-only request handling for the shared Centurion live terminal feed.
export module centurion.capabilities.live_terminal_feed;

import std;
import centurion.capabilities.live_terminal;

namespace centurion::capabilities::live_terminal_feed {

/// Request failures expose no session data.
export enum class failure {
  unknown_method, ///< The feed only accepts terminal.list and terminal.snapshot.
  invalid_input,  ///< The request parameters do not match the method.
  encoding,       ///< The reply could not be encoded.
};

/// Handles one feed request. The transport supplies an authenticated principal outside the request body.
/// @param registry The host's active terminal registry.
/// @param principal The caller identity established by the local transport.
/// @param method One of the two read-only terminal feed methods.
/// @param arguments The bounded JSON object for that method.
/// @return The JSON reply, or a fixed failure.
export auto call(live_terminal::registry const& registry, std::string_view principal, std::string_view method,
                 std::string_view arguments) -> std::expected<std::string, failure>;

} // namespace centurion::capabilities::live_terminal_feed
