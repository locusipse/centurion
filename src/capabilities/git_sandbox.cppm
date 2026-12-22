/// @file
/// @brief Runs the host's git under a macOS Seatbelt profile that names what it may read and write.
///
/// The host runs git over a worktree that a call's process may still be writing: a command of a concurrent call in the
/// same worktree, or a process that outlived its call. git looks at a path and then opens it, following links, so a
/// writer that swaps a link to a file it cannot read for a regular file of the same size makes git store that file's
/// bytes as the worktree's. A profile that lets git read the worktree, the repository's objects and the program, and
/// write only the store and the private index it was given, makes that open fail instead.
///
/// The profile is applied with `sandbox-exec`, which every macOS has: Centurion's own host commands must not depend on
/// an agent being installed, and the profile is a few lines that read as the grant they are. The calls that write the
/// worktree run under their own profile (Codex's); this one is the host's. A process that is already inside a profile
/// cannot apply another, so the host must not run in one.
export module centurion.capabilities.git_sandbox;

import std;

namespace centurion::capabilities::git_sandbox {

/// What a confined program may touch, besides the system's own libraries and the program itself. Every path is an
/// absolute path; a path that exists is named by its real path, as the sandbox compares real paths. The network is never
/// open.
export struct confinement {
  std::vector<std::filesystem::path> read_;  ///< Trees it may read.
  std::vector<std::filesystem::path> write_; ///< Trees it may read and write.
  std::vector<std::filesystem::path> files_; ///< Single files it may read and write, and a `.lock` file beside each.
};

/// The profile that confines @p program.
/// @param allowed What the program may touch.
/// @param program The executable, by its real path.
/// @return The profile text, or nothing when a path holds a character a profile cannot quote.
export [[nodiscard]] auto profile(confinement const& allowed, std::filesystem::path const& program) -> std::optional<std::string>;

/// The command line that runs @p argv confined. On macOS it is `sandbox-exec -p <profile> <argv>`; on another system,
/// where the host runs no agent call that writes a worktree, it is @p argv itself.
/// @param argv The program, by an absolute path, and its arguments.
/// @param allowed What it may touch.
/// @return The command line, or nothing when no sandbox is there to apply or a path cannot be quoted: the caller then
///         does not run the program.
export [[nodiscard]] auto command(std::vector<std::string> argv, confinement const& allowed)
    -> std::optional<std::vector<std::string>>;

/// The name `command` gives the confinement it applies, for the observation of a call that ran confined: `seatbelt_git` on
/// macOS, `none` where `command` confines nothing.
/// @return The name.
export [[nodiscard]] auto name() -> std::string_view;

} // namespace centurion::capabilities::git_sandbox
