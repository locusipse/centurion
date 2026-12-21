/// @file
/// @brief The native Docker control channel for the prepared Colours guests.
export module centurion.capabilities.session_docker;

import std;

namespace centurion::capabilities::session_docker {

/// Runs a bounded, noninteractive Docker control command from the trusted native caller.
/// @param socket Trusted absolute path of a local Unix socket.
/// @param args Docker subcommand and its arguments, with no host or context override.
/// @param deadline Monotonic deadline by which the process must exit and its stdout finish. Cleanup may wait briefly after it.
/// @param max_stdout Maximum size of privately captured stdout in bytes.
/// @return Exact stdout on a clean exit, or a fixed diagnostic. The caller separately verifies guest-side effects.
export [[nodiscard]] auto command(std::filesystem::path const& socket, std::span<std::string const> args,
                                  std::chrono::steady_clock::time_point deadline, std::size_t max_stdout = 64 * 1024)
    -> std::expected<std::string, std::string>;

/// Checks a selected Docker inspect report against the frozen Colours guest configuration.
/// @param report Exact output from the selected inspect template.
/// @param id Full, trusted container ID.
/// @param expected_name One of the prepared Colours guest names, without a leading slash.
/// @return Success when all the selected fields match, or a fixed diagnostic.
export [[nodiscard]] auto verify_inspection(std::string_view report, std::string_view id, std::string_view expected_name)
    -> std::expected<void, std::string>;

/// Inspects only the guest identity and isolation fields needed by the Colours profile.
/// @param socket Trusted absolute path of a local Unix socket.
/// @param id Full, trusted container ID.
/// @param expected_name One of the prepared Colours guest names, without a leading slash.
/// @param deadline Monotonic deadline for the inspect command.
/// @return Success when the running guest configuration matches, or a fixed diagnostic.
export [[nodiscard]] auto verify_guest(std::filesystem::path const& socket, std::string_view id, std::string_view expected_name,
                                       std::chrono::steady_clock::time_point deadline) -> std::expected<void, std::string>;

} // namespace centurion::capabilities::session_docker
