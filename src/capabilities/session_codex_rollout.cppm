/// @file
/// @brief Observes one pinned Codex turn without exporting its transcript.
export module centurion.capabilities.session_codex_rollout;

import std;

namespace centurion::capabilities::session_codex_rollout {

/// UTC interval from the matched Codex rollout events.
export struct turn_interval {
  std::uint64_t started_unix_ms_;  ///< Epoch milliseconds from the task-start event.
  std::uint64_t finished_unix_ms_; ///< Epoch milliseconds from the task-complete event.

  /// Compares two intervals.
  /// @param other The interval to compare.
  /// @return True when both timestamps match.
  auto operator==(turn_interval const& other) const -> bool = default;
};

/// The append-only evidence from the one rollout owned by a launch.
export struct evidence {
  std::string                  session_;       ///< Pinned client's session ID, empty until its rollout exists.
  std::string                  turn_;          ///< Vendor turn ID.
  std::string                  prompt_sha256_; ///< Hash of the exact submitted text, empty until observed.
  bool                         completed_{};   ///< The matching turn finished.
  bool                         present_{};     ///< A rollout file exists, even if its first row is incomplete.
  std::optional<turn_interval> timing_{};      ///< Positive interval, available only on the completed turn.

  /// Compares metadata observed before and after stopping the terminal.
  /// @param other The other observation.
  /// @return True when every recorded field agrees.
  auto operator==(evidence const& other) const -> bool = default;
};

/// Pinned Codex source for the selected native launch.
export enum class launch_source {
  interactive, ///< The pinned TUI writes a `cli` rollout.
  exec,        ///< The pinned non-ephemeral exec writes an `exec` rollout.
};

/// Tests whether the completed exec rollout corroborates the stdout thread and frozen prompt.
/// @param observed Bounded guest projection.
/// @param thread Codex thread identifier from a successful stdout envelope.
/// @param digest SHA-256 of the exact approved prompt.
/// @return True only for a matching completed turn with a positive interval.
export auto corroborates_exec(evidence const& observed, std::string_view thread, std::string_view digest) -> bool;

/// Reads bounded, projected metadata from the disposable guest.
/// @param socket Local Docker socket.
/// @param guest Already attested full guest ID.
/// @param deadline Time bound for the observer.
/// @param source The exact pinned Codex launch source the observer must read.
/// @return The observed evidence, or a refusal for an ambiguous or unavailable source.
export auto collect(std::filesystem::path const& socket, std::string_view guest, std::chrono::steady_clock::time_point deadline,
                    launch_source source = launch_source::interactive) -> std::expected<evidence, std::string>;

/// Preserves a completed rollout in the guest and frees its active slot for the next task.
/// @param socket Local Docker socket.
/// @param guest Already attested full guest ID.
/// @param attempt Engine attempt UUID used for the archive name.
/// @param deadline Time bound for the archive.
/// @return Success, or a fixed refusal.
export auto archive(std::filesystem::path const& socket, std::string_view guest, std::string_view attempt,
                    std::chrono::steady_clock::time_point deadline) -> std::expected<void, std::string>;

/// Signals the owned guest-side timer, if it is still running.
/// @param socket Local Docker socket.
/// @param guest Already attested full guest ID.
/// @param attempt Engine attempt UUID set in the native launch environment.
/// @param deadline Time bound for the signal request.
/// @return Success, or a fixed refusal if the target is ambiguous.
export auto stop(std::filesystem::path const& socket, std::string_view guest, std::string_view attempt,
                 std::chrono::steady_clock::time_point deadline) -> std::expected<void, std::string>;

} // namespace centurion::capabilities::session_codex_rollout
