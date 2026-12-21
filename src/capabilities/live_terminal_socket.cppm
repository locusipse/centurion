/// @file
/// @brief The same-user local socket for the shared live terminal feed.
export module centurion.capabilities.live_terminal_socket;

import std;
import centurion.capabilities.live_terminal;

namespace centurion::capabilities::live_terminal_socket {

/// Owns a read-only local listener and removes its endpoint when it stops.
export class server {
  struct state;
  std::unique_ptr<state> _state;
  explicit server(std::unique_ptr<state> active) noexcept;

public:
  /// Transfers ownership of the listener.
  /// @param other Server to transfer.
  server(server&& other) noexcept;
  /// Stops the listener and closes its endpoint.
  ~server();

  /// Starts an endpoint in a private, host-owned directory and admits only peers of the owner's UID.
  /// @param path New absolute socket path.
  /// @param registry The active terminals owned by this server's host.
  /// @param principal Fixed server-assigned principal for the admitted local peer.
  /// @return The listener, or a fixed diagnostic. An existing socket is left in place.
  [[nodiscard]] static auto start(std::filesystem::path const& path, std::shared_ptr<live_terminal::registry> registry,
                                  std::string principal) -> std::expected<server, std::string>;
};

/// Makes one bounded request over the same-user Unix socket.
/// @param path The local feed's socket path.
/// @param method A read-only terminal feed method.
/// @param arguments The method's JSON arguments.
/// @return The JSON result on success, or a fixed diagnostic.
export auto call(std::filesystem::path const& path, std::string_view method, std::string_view arguments)
    -> std::expected<std::string, std::string>;

} // namespace centurion::capabilities::live_terminal_socket
