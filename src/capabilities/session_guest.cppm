/// @file
/// @brief The checked fixture surface of a disposable Colours guest.
export module centurion.capabilities.session_guest;

import std;
import centurion.capabilities.colours_fixture;
import centurion.capabilities.session_profile;

namespace centurion::capabilities::session_guest {

/// A complete validated fixture checkpoint read from the guest.
export struct checkpoint {
  colours_fixture::notes notes_; ///< The state of the approved notes file.
  colours_fixture::count count_; ///< The state of the approved count file.
};

/// Reads the bounded fixture state using a fixed command inside a previously attested guest.
/// @param socket The trusted local Docker socket.
/// @param guest The full identity of the isolated guest.
/// @param deadline Deadline for the local Docker invocation.
/// @param revision Which fixed filenames the fixture permits.
/// @return Only a recognized fixture state, or a sanitized reason for refusal.
export [[nodiscard]] auto inspect_fixture(std::filesystem::path const& socket, std::string_view guest,
                                          std::chrono::steady_clock::time_point deadline,
                                          session_profile::fixture_revision revision = session_profile::fixture_revision::legacy)
    -> std::expected<checkpoint, std::string>;

/// Decodes only the ten permitted checkpoints, keeping all other guest output out of receipts.
/// @param code The exact stdout from the bounded checker.
/// @return The checkpoint if the output is an exact response.
export [[nodiscard]] auto decode_checkpoint(std::string_view code) -> std::optional<checkpoint>;

} // namespace centurion::capabilities::session_guest
