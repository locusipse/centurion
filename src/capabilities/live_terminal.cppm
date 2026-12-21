/// @file
/// @brief Process-local registry of owned terminal sessions and their latest visible screens.
export module centurion.capabilities.live_terminal;

import std;

namespace centurion::capabilities::live_terminal {

/// Immutable workflow identity of the terminal owned by a worker.
export struct attempt {
  std::string run_;      ///< Owning run identifier.
  std::string activity_; ///< Owning activity identifier.
  std::string attempt_;  ///< Owning attempt identifier.
};

/// Discovery metadata. Session identifiers are distinct even across retries.
export struct entry {
  std::string session_; ///< Opaque session identifier.
  attempt     owner_;   ///< Workflow identity authorized for this session.
};

/// Access established by the host for the current viewer and owning run.
export enum class access {
  denied,   ///< Neither discoverable nor readable.
  metadata, ///< Discoverable without screen contents.
  screen,   ///< Screen visibility is allowed if the producer profile also allows it.
};

/// The host's live authorization hook, called with an authenticated principal and run ID.
export using authorize = std::function<access(std::string_view principal, std::string_view run)>;

/// Rendered screen text and native dimensions. The producer applies the profile's content policy first.
export struct screen {
  std::uint16_t columns_{}; ///< Native terminal width.
  std::uint16_t rows_{};    ///< Native terminal height.
  std::string   text_;      ///< Visible text and line breaks.

  /// @param other Screen to compare.
  /// @return True when the dimensions and rendered text match.
  auto operator==(screen const& other) const -> bool = default;
};

/// The result of an authorized snapshot request.
export enum class availability {
  unavailable, ///< Session is absent or invisible to this principal.
  withheld,    ///< Session is visible but its content may not be read.
  waiting,     ///< The first screen has yet to arrive.
  unchanged,   ///< The caller already has the current revision.
  ready,       ///< A screen and revision are present.
};

/// The current screen response.
export struct snapshot {
  availability          state_{availability::unavailable}; ///< Visibility and update state.
  std::uint64_t         revision_{};                       ///< Revision when ready or unchanged.
  std::optional<screen> screen_{};                         ///< Latest frame when ready.
};

/// Optional exact filters for discovery.
export struct filter {
  std::string_view run_{};     ///< Limit results to this run when given.
  std::string_view attempt_{}; ///< Limit results to this attempt when given.
};

struct registry_state;

/// A worker-owned lease. Destruction removes the registry entry and its frame.
export class registration {
  std::weak_ptr<registry_state> _state;
  std::string                   _id;

  friend class registry;
  registration(std::shared_ptr<registry_state> const& state, std::string id);

public:
  /// Transfers ownership of the registration.
  /// @param other Registration to transfer.
  registration(registration&& other) noexcept;
  /// Transfers ownership and removes any registration previously held here.
  /// @param other Registration to transfer.
  /// @return This registration.
  auto operator=(registration&& other) noexcept -> registration&;
  /// Removes the session after exit or worker unwinding.
  ~registration();

  /// @return The opaque identifier for the lifetime of this registration.
  [[nodiscard]] auto id() const noexcept -> std::string_view;

  /// Publishes a bounded, policy-filtered rendered frame to an active session.
  /// @param frame Frame to publish. Identical frames share a revision.
  /// @return True if accepted. Withheld sessions never retain a frame.
  [[nodiscard]] auto publish(screen frame) const -> bool;

  /// Withdraws a previously published frame. A later frame receives a new revision.
  void withdraw() const noexcept;

  /// Removes this registration immediately.
  void reset() noexcept;
};

/// Tracks active terminals and checks access afresh for discovery and snapshot requests.
export class registry {
  std::shared_ptr<registry_state> _state;
  authorize                       _authorize;

  [[nodiscard]] auto permission(std::string_view principal, std::string_view run) const noexcept -> access;

public:
  /// Creates the host registry with a run access resolver. An empty resolver always denies.
  /// @param policy The host's thread-safe run access check.
  explicit registry(authorize policy);
  registry(registry const&)                    = delete;
  auto operator=(registry const&) -> registry& = delete;

  /// Registers a terminal under its exact workflow identity.
  /// @param owner The owned activity attempt.
  /// @param allow_content Whether the profile allows retaining an in-memory screen.
  /// @return The terminal lease, or empty for invalid identity or exhausted capacity.
  [[nodiscard]] auto activate(attempt owner, bool allow_content = false) -> std::optional<registration>;

  /// Lists authorized entries with optional identity filters.
  /// @param principal The authenticated viewer's principal.
  /// @param selection Optional exact filters.
  /// @return Only active entries visible to the principal.
  [[nodiscard]] auto list(std::string_view principal, filter selection = {}) const -> std::vector<entry>;

  /// Reads the current screen when the principal and producer profile both permit it.
  /// @param principal The authenticated viewer's principal.
  /// @param id The opaque identifier previously obtained from discovery.
  /// @param revision The viewer's current revision, or zero for the first read.
  /// @return Content or a fixed availability state.
  [[nodiscard]] auto read(std::string_view principal, std::string_view id, std::uint64_t revision = 0) const -> snapshot;
};

} // namespace centurion::capabilities::live_terminal
