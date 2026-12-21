/// @file
/// @brief The filesystem checks for the disposable Colours acceptance fixture.
export module centurion.capabilities.colours_fixture;

import std;

namespace centurion::capabilities::colours_fixture {

/// The expected Notes state before either writing task, after T-001, or after T-002.
export enum class notes {
  absent,   ///< The scratch fixture has no NOTES.md.
  empty,    ///< The provisioned Git fixture has an empty NOTES.md.
  red,      ///< T-001 wrote exactly one red line.
  red_blue, ///< T-002 appended exactly one blue line.
  green,    ///< T-004 wrote exactly one green line.
};

/// The independent state of the count from T-003.
export enum class count {
  absent,  ///< COLOURS.md has yet to be written.
  written, ///< COLOURS.md contains the count two on one line.
};

/// Checks the complete project surface at a quiescent fixture checkpoint.
/// @param root Absolute path naming the fixture directory. The caller trusts its ancestors and keeps the fixture stable
/// during inspection.
/// @param expected_notes Exact NOTES.md state.
/// @param expected_count Exact COLOURS.md state.
/// @param allow_git_directory Permit an opaque top-level .git directory. The caller must enforce read-only access
/// to Git metadata throughout the fixture run.
/// @return Success if the checkpoint matches, or which check failed.
export [[nodiscard]] auto verify(std::filesystem::path const& root, notes expected_notes, count expected_count,
                                 bool allow_git_directory = false) -> std::expected<void, std::string>;

} // namespace centurion::capabilities::colours_fixture
