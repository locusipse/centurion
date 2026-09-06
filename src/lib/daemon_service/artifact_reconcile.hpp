/**
 * @file
 * @brief Declares restart reconciliation for staged and published artifacts.
 *
 * Startup uses this private contract to compare durable artifact state with bounded filesystem evidence and converge
 * interrupted uploads or publications before serving artifact operations.
 * @see artifact_service.hpp
 * @see artifact_readiness.hpp
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>

namespace centurion::store {
class database;
} // namespace centurion::store

namespace centurion::service {

/** @brief Aggregate outcome of one startup reconciliation pass over non-terminal uploads (ADR-0032). */
struct artifact_reconciliation_summary {
  std::size_t scanned_{};       /**< Non-terminal (`staging`/`committing`) uploads examined. */
  std::size_t published_{};     /**< `committing` uploads whose interrupted publication was completed. */
  std::size_t truncated_{};     /**< `staging` uploads whose uncommitted trailing bytes were truncated. */
  std::size_t consistent_{};    /**< `staging` uploads already matching their durable committed offset. */
  std::size_t failed_closed_{}; /**< Uploads failed closed on missing, short, replaced, or ambiguous evidence. */
};

/**
 * @brief Reconcile durable artifact-upload staging against confined filesystem
 *        evidence at daemon startup, before the service accepts traffic (ADR-0032).
 *
 * Protobuf-free composition entry point (mirrors the daemon's other `make_*`
 * startup operations): opens the artifact and console repositories over
 * @p database and runs exactly one reconciliation pass over its confined staging
 * and published roots.
 * @param database Open durable store the reconciler reads and writes.
 * @param staging_root Confined daemon-owned directory holding in-progress upload objects.
 * @param published_root Confined daemon-owned directory holding published artifact objects.
 * @param artifact_chunk_bytes Frozen service-plane ceiling for one transfer chunk.
 * @param artifact_total_bytes Frozen service-plane ceiling for one artifact object.
 * @return Aggregate reconciliation counts, or a human-readable failure message.
 */
auto reconcile_staged_artifacts(store::database& database, const std::filesystem::path& staging_root,
                                const std::filesystem::path& published_root, std::size_t artifact_chunk_bytes,
                                std::uint64_t artifact_total_bytes)
    -> std::expected<artifact_reconciliation_summary, std::string>;

} // namespace centurion::service
