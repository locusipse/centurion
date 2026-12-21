/// @file
/// @brief Resolves the fixed Colours tasks and vendor launch profiles for the controlled Linux guest.
export module centurion.capabilities.session_profile;

import std;

namespace centurion::capabilities::session_profile {

/// Identity and deadline from the host's fixed Colours request.
export struct request {
  std::string_view vendor_;      ///< The requested vendor identity.
  std::string_view mode_;        ///< The requested launch mode.
  std::string_view fixture_;     ///< The fixed Colours fixture identity.
  std::string_view profile_;     ///< The profile bound to that vendor and mode.
  std::string_view task_;        ///< The approved task identity.
  std::string_view task_sha256_; ///< The lowercase SHA-256 of the approved prompt.
  std::uint64_t    deadline_ms_; ///< Positive duration at most the native Colours bound.
};

/// Arguments and environment to use inside the pinned guest after the host authorizes and isolates it.
export struct launch {
  std::filesystem::path                            cwd_;                 ///< Guest fixture directory.
  std::vector<std::string>                         argv_;                ///< Pinned executable and its fixed arguments.
  std::vector<std::pair<std::string, std::string>> environment_;         ///< Explicit guest variables without secrets.
  std::optional<std::string_view>                  interactive_prompt_;  ///< Static task text to send only after readiness.
  std::string_view                                 vendor_version_;      ///< Version expected in the pinned guest image.
  std::chrono::milliseconds                        deadline_;            ///< Validated duration of the call.
  bool                                             terminal_replies_;    ///< Whether the PTY may answer device queries.
  bool                                             inherit_environment_; ///< Whether the producer may inherit child variables.
};

/// File and prompt identities for the built-in regression and authored fixture.
export enum class fixture_revision {
  legacy,    ///< The original NOTES.md and COLOURS.md regression fixture.
  workbench, ///< The authored notes.txt and count.txt fixture.
};

/// Return the name carried in scope and receipt records for this revision.
/// @param revision The host-selected fixture revision.
/// @return The fixed identity used by its grant and receipts.
export auto fixture_id(fixture_revision revision) -> std::string_view;

/// Return the fixed output file for an approved task.
/// @param id The frozen Colours task reference.
/// @param revision The fixture version that owns the file.
/// @return The approved basename, or no value for an unknown task.
export auto output_name(std::string_view id, fixture_revision revision) -> std::optional<std::string_view>;

/// Looks up the canonical task prompt used by the workflow and native profile.
/// @param id The frozen Colours task reference.
/// @param revision The fixture version that owns the prompt.
/// @return The static prompt, or no value for an unknown task.
export [[nodiscard]] auto approved_task(std::string_view id, fixture_revision revision = fixture_revision::legacy)
    -> std::optional<std::string_view>;

/// Resolves the exact profile and prompt digest. The returned arguments are for the pinned guest only.
/// @param wanted The native request identity and duration.
/// @return The launch parameters, or a fixed message describing the invalid request.
export [[nodiscard]] auto resolve(request const& wanted) -> std::expected<launch, std::string>;

} // namespace centurion::capabilities::session_profile
