/// @file
/// @brief Publishes approved file evidence for an activity receipt.
export module centurion.capabilities.retained_artifact;
import std;

namespace centurion::capabilities::retained_artifact {
/// Identifies a verified blob without disclosing an operator path.
export struct descriptor {
  std::string name_;   ///< Display and download name.
  std::string sha256_; ///< Digest of the exact file bytes.
  std::size_t size_;   ///< File size in bytes.
};

/// Atomically publish explicitly released bytes in an operator-owned private directory.
/// @param directory Existing evidence directory belonging to this run.
/// @param name Single ASCII filename.
/// @param bytes Content the producer is authorized to release.
/// @return Receipt descriptor after publication, or no value when publication failed.
export auto publish(std::filesystem::path const& directory, std::string_view name, std::string_view bytes)
    -> std::optional<descriptor>;
} // namespace centurion::capabilities::retained_artifact
