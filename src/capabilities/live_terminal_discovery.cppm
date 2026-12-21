/// @file
/// @brief Discovers active terminals across a local collection of private run directories.
export module centurion.capabilities.live_terminal_discovery;

import std;
import centurion.capabilities.live_terminal;

namespace centurion::capabilities::live_terminal_discovery {

/// An active terminal and the private endpoint that returned it.
export struct located_terminal {
  live_terminal::entry  terminal_; ///< The terminal's session and workflow identity.
  std::filesystem::path socket_;   ///< The checked socket to use for snapshots.
};

/// Reads the authorized terminal list from a socket or its sibling runtime feeds.
/// @param target An absolute socket path or the absolute parent of private run evidence directories.
/// @return Active terminals in stable order, or a fixed diagnostic if the target is invalid.
export auto list(std::filesystem::path const& target) -> std::expected<std::vector<located_terminal>, std::string>;

/// Resolves a session ID to one checked endpoint.
/// @param target An absolute socket path or the absolute parent of private run evidence directories.
/// @param session Session ID returned by discovery.
/// @return The endpoint, or a diagnostic when the session is absent or ambiguous.
export auto locate(std::filesystem::path const& target, std::string_view session)
    -> std::expected<std::filesystem::path, std::string>;

} // namespace centurion::capabilities::live_terminal_discovery
