/// @file
/// @brief Installs and reads the bounded interactive Claude lifecycle bridge inside a prepared guest.
export module centurion.capabilities.session_claude_hooks;

import centurion.capabilities.session_claude_observer;
import std;

namespace centurion::capabilities::session_claude_hooks {

/// Creates a new private hook directory inside the prepared guest.
/// @param socket Local Docker socket.
/// @param guest Full ID of the already attested guest.
/// @param expected_session The lowercase UUID selected for this Claude session.
/// @param deadline Deadline for the bounded Docker command.
/// @return Success only when the script and empty spool were created exclusively.
export [[nodiscard]] auto prepare(std::filesystem::path const& socket, std::string_view guest, std::string_view expected_session,
                                  std::chrono::steady_clock::time_point deadline) -> std::expected<void, std::string>;

/// Creates the explicit Claude `--settings` value for the prepared session.
/// @param expected_session The lowercase UUID used in prepare and at Claude launch.
/// @return Fixed synchronous lifecycle hook settings, or a diagnostic for invalid input.
export [[nodiscard]] auto settings(std::string_view expected_session) -> std::expected<std::string, std::string>;

/// Decodes a bounded, complete snapshot of the sanitized event spool.
/// @param snapshot Newline-delimited records, or an empty spool before any lifecycle event.
/// @param expected_session The lowercase UUID selected for the owned Claude session.
/// @return The complete snapshot, or a fixed diagnostic without rejected data.
export [[nodiscard]] auto decode_spool(std::string_view snapshot, std::string_view expected_session)
    -> std::expected<std::vector<session_claude_observer::event>, std::string>;

/// Reads a fresh complete snapshot of the sanitized spool from the prepared guest.
/// @param socket Local Docker socket.
/// @param guest Full ID of the already attested guest.
/// @param expected_session The lowercase UUID used in prepare and at Claude launch.
/// @param deadline Deadline for the bounded Docker command.
/// @return Events in spool order. A caller polling repeatedly tracks its previously consumed prefix.
export [[nodiscard]] auto collect(std::filesystem::path const& socket, std::string_view guest, std::string_view expected_session,
                                  std::chrono::steady_clock::time_point deadline)
    -> std::expected<std::vector<session_claude_observer::event>, std::string>;

} // namespace centurion::capabilities::session_claude_hooks
