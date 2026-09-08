/**
 * @file
 * @brief Implements reference-aware reclamation of runtime-owned extension-evidence staging.
 *
 * The sweep enumerates confined staged objects, asks the durable store which of them nothing
 * references, and deletes exactly that subset.
 * @see evidence_staging.hpp
 */
#include "evidence_staging.hpp"

#include <algorithm>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

import centurion.store;

namespace centurion::service {
namespace {

/**
 * A staged object key is usable only when it names one component directly inside the root. This
 * rejects separators, `.`/`..`, and anything that would normalize to a different parent.
 */
auto confined_key(const std::filesystem::path& root, const std::filesystem::path& entry) -> bool {
  const auto name = entry.filename().string();
  if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) {
    return false;
  }
  const auto candidate = (root / name).lexically_normal();
  return candidate.parent_path() == root && candidate.filename() == std::filesystem::path(name);
}

} // namespace

auto reclaim_evidence_staging(store::activity_repository& activities, const std::filesystem::path& evidence_root)
    -> std::expected<evidence_staging_summary, std::string> {
  evidence_staging_summary summary{};
  std::error_code          ec;
  if (!std::filesystem::is_directory(evidence_root, ec)) {
    // Nothing has ever been staged. That is a clean sweep, not a failure.
    return summary;
  }

  std::vector<std::string> candidates;
  for (const auto& entry : std::filesystem::directory_iterator(evidence_root, ec)) {
    if (ec) {
      return std::unexpected(std::string("could not enumerate the evidence staging root"));
    }
    // Deliberately no-follow: a symlink is not runtime-owned staging, and resolving one would let
    // a link decide what this sweep considers a candidate.
    std::error_code status_error;
    const auto      status = std::filesystem::symlink_status(entry.path(), status_error);
    if (status_error || !std::filesystem::is_regular_file(status) || !confined_key(evidence_root, entry.path())) {
      ++summary.skipped_;
      continue;
    }
    ++summary.scanned_;
    candidates.push_back(entry.path().filename().string());
  }
  if (ec) {
    return std::unexpected(std::string("could not enumerate the evidence staging root"));
  }
  if (candidates.empty()) {
    return summary;
  }

  auto reclaimable = activities.reclaimable_staged_objects(candidates);
  if (!reclaimable) {
    return std::unexpected(std::string(reclaimable.error().message()));
  }
  const std::unordered_set<std::string> unreferenced(reclaimable->begin(), reclaimable->end());
  for (const auto& key : candidates) {
    if (!unreferenced.contains(key)) {
      ++summary.retained_;
      continue;
    }
    std::error_code removal;
    std::filesystem::remove(evidence_root / key, removal);
    if (removal) {
      return std::unexpected(std::string("could not remove an unreferenced staged evidence object"));
    }
    ++summary.reclaimed_;
  }
  return summary;
}

} // namespace centurion::service
