/**
 * @file
 * @brief Declares reference-aware reclamation of runtime-owned extension-evidence staging.
 *
 * Startup uses this private contract to delete staged objects that no committed effect record
 * references, while retaining every object that one does.
 * @see artifact_reconcile.hpp
 */
#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>

namespace centurion::store {
class activity_repository;
} // namespace centurion::store

namespace centurion::service {

/** @brief Aggregate outcome of one reference-aware evidence-staging sweep (ADR-0045). */
struct evidence_staging_summary {
  std::size_t scanned_{};   /**< Confined staged objects found under the evidence root. */
  std::size_t reclaimed_{}; /**< Objects no effect record referenced, and which were deleted. */
  std::size_t retained_{};  /**< Objects a committed effect record references, and which were kept. */
  std::size_t skipped_{};   /**< Entries that were not confinable single-component regular files. */
};

/**
 * @brief Reclaim evidence staging by reference rather than by age (ADR-0045).
 *
 * Reclamation asks the durable store which of the objects actually present are referenced by no
 * effect record, and deletes only those. Retention is deliberately by *any* record rather than by
 * live attempt: evidence proving a completed effect must stay readable long after the attempt that
 * wrote it ended, so a time-based sweep would delete output that committed evidence still names.
 *
 * The store answers the reference question as a pure read and never touches the filesystem; this
 * caller owns the deletion, exactly as ADR-0032 keeps the artifact rename outside the store
 * transaction. Deletion is confined to single-component regular files directly under
 * @p evidence_root, so a crafted or corrupted key can never reach outside it.
 *
 * @param activities Durable activity repository owning effect records.
 * @param evidence_root Confined runtime-owned directory holding staged evidence objects.
 * @return Aggregate sweep counts, or a human-readable failure message.
 */
auto reclaim_evidence_staging(store::activity_repository& activities, const std::filesystem::path& evidence_root)
    -> std::expected<evidence_staging_summary, std::string>;

} // namespace centurion::service
