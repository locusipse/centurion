/// @file
/// @brief Slots of a pool, passed on to the commands their holder runs, and the label of a holder outside a run.
///
/// A holder of slots writes a small file beside the engine database, keeps an exclusive `flock` on it while it holds
/// them, and names the file in `CENTURION_POOL_LEASE` of the commands it runs. A command that then asks for a slot of
/// such a pool reads the file and uses the holder's slots instead of waiting for them, which it would do for ever. The
/// lock is what makes the name safe to pass on: the file of a holder that ended, or was killed, is not locked, so a
/// process that outlived it, or a copy of its environment kept for later, waits its turn like any other. A copy of the
/// environment used while the holder still holds the slots counts as inside it. A lease taken inside another names it,
/// so that the slots of every holder above are still found.
///
/// A lease lies in `<database>.leases/`, or, where that cannot be written, as in a sandbox, in a directory of the
/// user's own under `$TMPDIR` (else `/tmp`).
export module centurion.pool_lease;

import std;

namespace centurion::pool_lease {

/// The variable that names the lease file of the slots the process's starter holds.
export inline constexpr std::string_view lease_variable = "CENTURION_POOL_LEASE";

/// The variable that names the engine database whose pools a run's step uses. A step's environment is closed, so the
/// pool commands could not find it otherwise.
export inline constexpr std::string_view database_variable = "CENTURION_POOL_DATABASE";

/// Slots of one pool.
export struct holding {
  std::string   pool_;    ///< The pool.
  std::uint32_t slots_{}; ///< Its slots.
  /// Compares both fields.
  /// @return Whether they are equal.
  auto operator==(holding const&) const -> bool = default;
};

/// What a lease file says.
export struct record {
  std::string          database_; ///< The engine database, absolute, whose pools the slots are of.
  std::vector<holding> holdings_; ///< What is held.
  std::string          parent_{}; ///< The lease this one was taken under; empty for none.
};

/// The most leases followed from one to the ones it was taken under.
export inline constexpr std::size_t max_depth = 32;

/// A lease this process keeps: the file is locked until the object goes, and is then removed. Move-only.
export class lease {
  int                   _descriptor{-1};
  std::filesystem::path _path;

  record _record;

  lease(int descriptor, std::filesystem::path path, record what) noexcept;

public:
  lease(lease const&)                    = delete;
  auto operator=(lease const&) -> lease& = delete;
  /// Moves a lease.
  /// @param other The lease to move from.
  lease(lease&& other) noexcept;
  auto operator=(lease&&) -> lease& = delete;
  /// Removes the file and drops the lock.
  ~lease();

  /// Writes a lease file for @p what, and removes the files beside it that no holder keeps.
  /// @param what The database, the slots and the lease it is taken under.
  /// @return The lease, or why it could not be written.
  [[nodiscard]] static auto make(record const& what) -> std::expected<lease, std::string>;

  /// The file, which `CENTURION_POOL_LEASE` names.
  /// @return Its path.
  [[nodiscard]] auto path() const noexcept -> std::filesystem::path const&;

  /// Says that the slots are no longer held, and keeps the lease, so that the leases above it are still found through
  /// it. A lease whose file cannot be rewritten ends instead.
  auto drop_slots() noexcept -> void;

  /// Ends the lease now: a command that reads it later takes a slot of its own.
  auto end() noexcept -> void;
};

/// Reads a lease file that a live holder keeps.
/// @param path The file.
/// @return What it says; none when there is no such file, no process keeps it locked, it is not this user's alone to
///         write or it is not a lease.
export [[nodiscard]] auto read(std::filesystem::path const& path) -> std::optional<record>;

/// The slots held by the lease at @p path and by those it was taken under, as far as each is still kept.
/// @param path The nearest lease.
/// @param of_database Whether a lease's database is the one asked about.
/// @return The holdings of that database, the nearest holder's first.
export [[nodiscard]] auto holdings(std::filesystem::path const& path, std::function<bool(std::string_view)> const& of_database)
    -> std::vector<holding>;

/// What a step of a run is given: the variables to add to its commands, and the lease that lives as long as the call.
export struct step {
  std::vector<std::pair<std::string, std::string>> environment_; ///< Name and value.
  std::shared_ptr<lease>                           lease_;       ///< None for a step that holds no slot.
};

/// Gives a step what it needs, by the id of its activity. A capability that runs commands calls it for each call. It
/// never stops the call: what cannot be found out or written is left out.
export using provider = std::function<step(std::string_view activity_id)>;

/// The most bytes of a label.
export inline constexpr std::size_t max_label_bytes = 160;

/// The label of a command that holds or waits for slots outside a run, which `pool list` shows to whoever reads it: its
/// words joined, with control characters and bytes that are not UTF-8 replaced, and cut to `max_label_bytes`. For an
/// interpreter given its command as a string only the program and the option are kept. When anything else looks like a
/// secret or could announce one, only the program's name is kept, followed by `…`. A short option with a value attached
/// that is not plainly harmless is replaced by `…`.
/// @param words The command line. Nothing in it is expanded.
/// @return The label.
export [[nodiscard]] auto label_of(std::span<std::string const> words) -> std::string;

} // namespace centurion::pool_lease
