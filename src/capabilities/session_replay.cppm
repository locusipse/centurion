/// @file
/// @brief Runs session.run against approved, bounded receipts without launching a terminal or reading live data.
export module centurion.capabilities.session_replay;

import centurion.capability;
import centurion.engine.capability;
import std;

namespace centurion::capabilities::session_replay {

/// The fixed outcomes an approved replay record can establish.
export enum class outcome {
  completed,        ///< The recorded task completed.
  blocked,          ///< The recorded task stopped at a permission or trust boundary.
  timed_out,        ///< The recorded task reached its deadline.
  failed,           ///< The recorded task reported failure.
  evidence_failure, ///< Evidence for the recorded task could not be finalized.
};

/// The trusted approval for one exact session.run input and its sanitized result.
export struct record {
  std::uint32_t contract_version_{1};        ///< The approved session.run contract version.
  std::string   input_sha256_;               ///< Digest of the canonical session.run input.
  std::string   task_sha256_;                ///< Digest of the approved immutable task.
  std::string   fixture_;                    ///< Stable identifier of the approved fixture.
  std::string   profile_;                    ///< Stable identifier of the approved profile.
  outcome       result_{outcome::completed}; ///< Fixed outcome approved for replay.
};

/// The descriptor of the `session.run` replay implementation: the v1 contract, labelled `replay`.
/// @return The descriptor.
export [[nodiscard]] auto descriptor() -> engine::capability::capability_descriptor;

/// Validates a session.run input and hashes its canonical JSON in lexicographic key order.
/// @param input_json A bounded JSON document containing only the seven v1 input fields.
/// @return The lowercase SHA-256 digest, or a fixed validation message.
export [[nodiscard]] auto input_digest(std::string_view input_json) -> std::expected<std::string, std::string>;

/// @brief Builds the session.run v1 replay capability from a trusted set of approved records.
/// @param approved The bounded set of approved records, with one record per input digest.
/// @return The replay implementation, or a fixed validation message if the set is invalid.
export [[nodiscard]] auto make(std::vector<record> approved)
    -> std::expected<std::shared_ptr<capability::declared_capability>, std::string>;

} // namespace centurion::capabilities::session_replay
