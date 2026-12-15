/// @file
/// @brief The `store.read` capability (ADR-0094 section 2): reads rows of Centurion's own store that the CLI wrote, for a
/// workflow that needs them, such as a gate's answer or a steering note. The engine sees a name, a record kind and a list
/// of keys; the rows are Centurion's, in a file of its own (ADR-0084). A read never migrates or changes the store.
///
/// A call is scoped to the calling run's root. A gate answer is also limited to the gates the caller itself opened, and a
/// steering note to the notes whose target is the caller. A row outside the scope is reported as missing, never as
/// forbidden, so a run cannot probe other runs. `model_calls` has one key, `total`: the tree's calls summed (ADR-0125
/// section 3, the eval workflow's spend).
export module centurion.host.store_read_capability;

import std;
import centurion.engine.capability;
import centurion.host.store_capability;

namespace centurion::host::store_read_capability {

/// The capability a bundle is granted to call `centurion.store-read@1`.
export inline constexpr std::string_view capability_name = "store.read";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "store.read/sqlite@1";

/// The most keys one call reads.
export inline constexpr std::size_t max_keys = 32;
/// The most bytes of one key.
export inline constexpr std::size_t max_key_bytes = 192;

/// The key a gate answer is read under: the gate's key, a slash and the answer's identifier. Two gates of one run can have
/// answers with the same identifier, so the gate is part of the key.
/// @param gate_key The gate's key, `phase-N.gate-M`.
/// @param answer_id The answer attempt's identifier.
/// @return The key.
export [[nodiscard]] auto gate_answer_key(std::string_view gate_key, std::string_view answer_id) -> std::string;

/// The canonical (minified) input schema of `centurion.store-read@1`. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The canonical schema of the `store.read` grant limits.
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

/// Validates the grant limits of `store.read`: exactly `records`, a non-empty list of kinds a workflow may read
/// (`gate_answer`, `steering_note`, `model_calls`), without repeats.
/// @param limits_json The grant's limits object.
/// @return The limits, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_limits(std::string_view limits_json) -> std::expected<store_capability::limits, std::string>;

/// Builds the `store.read` v1 capability. A call opens a connection of its own, reads, and closes it. It defaults to
/// `run_again`: a read repeats safely. It blocks a worker of the capability's own small pool, so the engine's Lua executor
/// is never blocked. It takes the same settings as `store.put`, so both name one file and one engine database.
/// @param settings The store's file, the engine database's identity and the test probe.
/// @return The capability.
export [[nodiscard]] auto make(store_capability::options settings = {}) -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::host::store_read_capability
