/// @file
/// @brief The `workspace.read` capability behind `centurion.read_file@1`: one bounded read of one
/// regular file of the granted repository, carrying the engine's race-resistant file access.
///
/// The path is relative. Every component is opened from the previous directory's handle with `O_NOFOLLOW`, starting
/// from a handle on the repository, so a symbolic link anywhere on the path, or one swapped in during the read, cannot
/// redirect it outside the repository. Only a regular file is read. Every end other than a refused grant is a result
/// with an `outcome`, so a workflow can hand a failure back to a model as a tool result.
export module centurion.capabilities.workspace_read;

import std;
import centurion.capability;

namespace centurion::capabilities::workspace_read {

/// The capability a bundle is granted to call `centurion.read_file@1`.
export inline constexpr std::string_view capability_name = "workspace.read";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "workspace.read/openat@1";
/// Bytes of a path, at most.
export inline constexpr std::size_t max_path_bytes = 4'096;
/// Bytes read by one call, at most and by default (256 KiB).
export inline constexpr std::uint64_t max_read_bytes = 262'144;
/// Encoded result bytes, at most and by default (384 KiB).
export inline constexpr std::uint64_t max_result_bytes = 393'216;

/// The grant: the repository and the limits it may lower.
export struct limits {
  std::filesystem::path repository_;                         ///< Absolute, the directory reads start from.
  std::uint64_t         max_read_bytes_{max_read_bytes};     ///< Bytes one call reads, at most.
  std::uint64_t         max_result_bytes_{max_result_bytes}; ///< Encoded result bytes, at most.
};

/// One call.
export struct input {
  std::string                  path_;     ///< Relative, UTF-8, no NUL, no `..` component.
  std::uint64_t                offset_{}; ///< The first byte to read.
  std::optional<std::uint64_t> length_;   ///< Bytes to read; absent means up to the read limit.
};

/// The canonical (minified) input schema of `centurion.read_file@1`. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The canonical schema of the grant limits.
/// @return The schema's canonical text.
export [[nodiscard]] auto limits_schema_json() -> std::string_view;
/// The lowercase SHA-256 of `input_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto input_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `result_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto result_schema_sha256() -> std::string;

/// Validates grant limits. The repository must be absolute; a limit may only be lowered.
/// @param text The limits as JSON.
/// @return The limits, or why they are refused.
export [[nodiscard]] auto validate_limits(std::string_view text) -> std::expected<limits, std::string>;

/// Validates the shape of one call's input. The path's rules are checked by `read`, so that a bad path is a result the
/// model can be told about, not a failed activity.
/// @param text The input as JSON.
/// @return The input, or why its shape is refused.
export [[nodiscard]] auto validate_input(std::string_view text) -> std::expected<input, std::string>;

/// Reads one file. It never follows a symbolic link and never reads outside @p granted's repository.
/// @param call The validated input.
/// @param granted The validated grant.
/// @return The result as canonical JSON: `outcome` `read` with `path`, `offset`, `length`, `size`, `truncated`,
/// `encoding` (`utf8` or `base64`), `content` and `sha256` (of the bytes read); or `outcome` one of `refused`,
/// `not_found`, `not_a_file`, `symlink`, `too_large` or `io_error` with `path` and a fixed `reason`. No absolute path
/// appears in a result.
export [[nodiscard]] auto read(input const& call, limits const& granted) -> std::string;

/// Builds the `workspace.read` v1 capability. Its default rule is `again`: a read repeats safely. Only a bundle installed
/// from a file is admitted, for the run's code and for whoever fixed its grants (`read_admission_refused` otherwise).
/// @return The capability.
export [[nodiscard]] auto make() -> std::shared_ptr<capability::declared_capability>;

} // namespace centurion::capabilities::workspace_read
