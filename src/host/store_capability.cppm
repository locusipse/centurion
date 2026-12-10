/// @file
/// @brief The `store.put` capability (ADR-0093 section 5): writes one record of a kind Centurion keeps to Centurion's
/// own store, under the call's root run. The engine sees a name, a record kind, a key and an opaque value; the rows
/// are Centurion's, in a file of its own (ADR-0084), and a reader reads that file, never the engine's history.
export module centurion.host.store_capability;

import std;
import centurion.engine.capability;

namespace centurion::host::store_capability {

/// The capability a bundle is granted to call `centurion.store@1`.
export inline constexpr std::string_view capability_name = "store.put";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "store.put/sqlite@1";

/// The most bytes of one call's value, before parsing. A record kind may bound itself tighter.
export inline constexpr std::size_t max_value_bytes = 262'144;

/// The kinds of record the store keeps. Each later kind needs its own ADR and its own table.
export enum class record_kind : std::uint8_t {
  plan, ///< A delivery run's plan revision, keyed by its revision number.
};

/// The name a record kind has in a call and in a grant.
/// @param kind The kind.
/// @return The name.
export [[nodiscard]] auto record_name(record_kind kind) -> std::string_view;

/// The canonical (minified) input schema of `centurion.store@1`. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The canonical schema of the `store.put` grant limits.
/// @return The schema's canonical text.
export [[nodiscard]] auto limits_schema_json() -> std::string_view;
/// The lowercase SHA-256 of `input_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto input_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `result_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto result_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `limits_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto limits_schema_sha256() -> std::string;

/// The closed grant limits of `store.put`: the kinds of record the run may write.
export struct limits {
  std::vector<record_kind> records_; ///< One or more kinds, each at most once.
};

/// Validates grant limits: exactly `records`, a non-empty list of known kinds without repeats.
/// @param limits_json The grant's limits object.
/// @return The limits, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string>;

/// What the tests watch. Production code passes none.
export struct probe {
  std::atomic<std::int64_t> puts_{0};              ///< Calls that reached the store, whatever they found there.
  std::atomic<std::int64_t> fail_after_commit_{0}; ///< How many next writes fail after they commit, as an unclear call would.
};

/// Where the capability writes and what it reports to a test.
export struct options {
  /// The store's file. Empty disables the store: a call fails `store_unavailable`.
  std::optional<std::filesystem::path> file_;
  /// The engine database this host serves, as `store::identity_of` names it (ADR-0094 section 0). `runtime_options` fills it
  /// from its `database`. A write to a store that belongs to another engine database fails `store_mismatch`; an empty
  /// identity fails `store_unavailable`.
  std::string identity_;
  /// A probe, shared with the test that made it; null in production.
  std::shared_ptr<probe> probe_;
};

/// Builds the `store.put` v1 capability. A call opens a connection of its own, writes in one transaction and commits
/// before it returns. It defaults to `run_again`: a retried call finds its record and changes nothing (the same content),
/// or is refused (other content under the same key). It blocks a worker of the capability's own small pool, so the
/// engine's Lua executor is never blocked.
/// @param settings The store's file and the test probe.
/// @return The capability.
export [[nodiscard]] auto make(options settings = {}) -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::host::store_capability
