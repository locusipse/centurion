/// @file
/// @brief The `store.put` capability (ADR-0093 section 5, ADR-0094 section 1): writes one record of a kind a workflow may
/// write to Centurion's own store, under the call's root run. The engine sees a name, a record kind, a key and an opaque
/// value; the rows are Centurion's, in a file of its own (ADR-0084), and a reader reads that file, never the engine's
/// history. The record kinds, their writers and their readers are named here, for `store.read` too.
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

/// The kinds of record the store keeps. Each later kind needs its own ADR and its own table. Who may write a kind is fixed
/// (ADR-0094 section 1): a workflow through `store.put`, the CLI directly, or a capability alone.
export enum class record_kind : std::uint8_t {
  plan,               ///< A delivery run's plan revision, keyed by its revision number. Written by a workflow.
  gate,               ///< A gate a workflow opens, keyed by the gate key. Written by a workflow.
  gate_settlement,    ///< The outcome of a gate, keyed by the gate key. Written by a workflow.
  delivery_request,   ///< What a person asked a delivery run to do (ADR-0096 section 4), keyed `request`. Written by a workflow.
  pull_request,       ///< The pull request text a delivery run presents (ADR-0096), keyed `pr`. Written by a workflow.
  review,             ///< A delivery round's review and its findings (ADR-0096), keyed by the round. Written by a workflow.
  decision,           ///< A delivery round's decision (ADR-0096), keyed by the round. Written by a workflow.
  gate_answer,        ///< An attempt to answer a gate. Written by the CLI; a workflow reads it with `store.read`.
  steering_note,      ///< A steering note for a run. Written by the CLI; a workflow reads it with `store.read`.
  workspace_snapshot, ///< A snapshot of a run's worktree (ADR-0095). Written by the workspace capability alone.
  eval_case,          ///< A case of an eval run (ADR-0125), keyed by its position. Written by a workflow.
  eval_summary,       ///< The summary of an eval run (ADR-0125), keyed `summary`. Written by a workflow.
  model_calls, ///< A root run's model calls summed (ADR-0126), keyed `total`. Written by the capabilities; a workflow reads it.
};

/// The name a record kind has in a call and in a grant.
/// @param kind The kind.
/// @return The name.
export [[nodiscard]] auto record_name(record_kind kind) -> std::string_view;

/// The record kind a name stands for, whoever writes it.
/// @param name The name in a call or a grant.
/// @return The kind, or none for a name the store does not keep.
export [[nodiscard]] auto record_kind_named(std::string_view name) -> std::optional<record_kind>;

/// Whether a workflow may write a kind through `store.put`.
/// @param kind The kind.
/// @return `true` for `plan`, `gate`, `gate_settlement`, `delivery_request`, `pull_request`, `review`, `decision`,
///         `eval_case` and `eval_summary`; `false` for the kinds the CLI or a capability writes.
export [[nodiscard]] auto workflow_writes(record_kind kind) -> bool;

/// Whether a workflow may read a kind through `store.read`.
/// @param kind The kind.
/// @return `true` for `gate_answer`, `steering_note` and `model_calls`.
export [[nodiscard]] auto workflow_reads(record_kind kind) -> bool;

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

/// The closed grant limits of `store.put` and `store.read`: the kinds of record the run may write, or read.
export struct limits {
  std::vector<record_kind> records_; ///< One or more kinds, each at most once.
};

/// Validates the grant limits of `store.put`: exactly `records`, a non-empty list of kinds a workflow may write, without
/// repeats.
/// @param limits_json The grant's limits object.
/// @return The limits, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string>;

/// Validates the grant limits of a store capability: exactly `records`, a non-empty list of known kinds without repeats,
/// each one that @p allowed accepts. `store.read` has its own wrapper around it.
/// @param limits_json The grant's limits object.
/// @param allowed Which kinds the capability's grant may name.
/// @return The limits, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_limits_for(std::string_view limits_json, bool (*allowed)(record_kind))
    -> std::expected<limits, std::string>;

/// What the tests watch. Production code passes none.
export struct probe {
  std::atomic<std::int64_t> puts_{0};              ///< Calls that reached the store, whatever they found there.
  std::atomic<std::int64_t> reads_{0};             ///< `store.read` calls that reached the store.
  std::atomic<std::int64_t> fail_after_commit_{0}; ///< How many next writes fail after they commit, as an unclear call would.
};

/// How the capability learns a case's own run for an `eval_case` (ADR-0125 section 6): the host that serves the eval binds
/// a lookup over the engine's child groups once its runtime is open, and the capability asks it when a case names the
/// group and the item that ran it. The workflow cannot see a child's identifier, so the row never takes one from it.
export class child_runs {
public:
  /// The identifier of the run that ran @p item of the child group @p group of the root run @p root_run_id, or none when
  /// there is no such item or it never started a run.
  using lookup =
      std::function<std::optional<std::string>(std::string_view root_run_id, std::string_view group, std::string_view item)>;

  /// Binds the lookup, or unbinds it with an empty one.
  /// @param found The lookup.
  void bind(lookup found);
  /// Whether a lookup is bound.
  /// @return `true` once `bind` was given one.
  [[nodiscard]] auto bound() const -> bool;
  /// Asks the lookup.
  /// @param root_run_id The root run.
  /// @param group The child group's command key.
  /// @param item The item's key.
  /// @return The run's identifier, or none.
  [[nodiscard]] auto find(std::string_view root_run_id, std::string_view group, std::string_view item) const
      -> std::optional<std::string>;

private:
  mutable std::mutex _mutex;
  lookup             _lookup;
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
  /// Where an `eval_case` finds its own run's identifier; null where no eval is served, and a case that names its run is then
  /// refused.
  std::shared_ptr<child_runs> children_{};
};

/// Builds the `store.put` v1 capability. A call opens a connection of its own, writes in one transaction and commits
/// before it returns. It defaults to `run_again`: a retried call finds its record and changes nothing (the same content),
/// or is refused (other content under the same key). It blocks a worker of the capability's own small pool, so the
/// engine's Lua executor is never blocked.
/// @param settings The store's file and the test probe.
/// @return The capability.
export [[nodiscard]] auto make(options settings = {}) -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::host::store_capability
