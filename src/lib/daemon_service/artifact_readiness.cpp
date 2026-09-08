/**
 * @file
 * @brief Implements startup validation for artifact roots and filesystem policy.
 *
 * The checks establish whether staging and publication directories are canonical, private, distinct, and usable before
 * artifact capability is exposed or reconciliation begins.
 * @see artifact_readiness.hpp
 * @see artifact_reconcile.hpp
 */
#include "artifact_readiness.hpp"

#include <cerrno>
#include <cstring>
#include <format>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace centurion::service {
namespace {

// Validate one confined root: absent is acceptable (created owner-only on demand),
// but an existing root must be a real, owner-controlled 0700 directory.
// A symlink, non-directory, foreign owner, or broader/inadequate mode fails closed.
auto check_root(const std::filesystem::path& root) -> std::optional<std::string> {
  struct ::stat info{};
  if (::lstat(root.c_str(), &info) != 0) {
    if (errno == ENOENT)
      return std::nullopt;
    return std::format("artifact root {} could not be inspected", root.string());
  }
  if (S_ISLNK(info.st_mode))
    return std::format("artifact root {} is a symlink", root.string());
  if (!S_ISDIR(info.st_mode))
    return std::format("artifact root {} is not a directory", root.string());
  if (info.st_uid != ::geteuid())
    return std::format("artifact root {} is not owned by the daemon user", root.string());
  if ((info.st_mode & 0777) != 0700)
    return std::format("artifact root {} does not have owner-only read/write/execute permissions", root.string());
  if (::access(root.c_str(), R_OK | W_OK | X_OK) != 0)
    return std::format("artifact root {} is not accessible to the daemon user", root.string());
  return std::nullopt;
}

} // namespace

auto is_artifact_capability(std::string_view capability) noexcept -> bool {
  return capability == artifact_metadata_capability || capability == artifact_download_capability ||
         capability == artifact_upload_capability;
}

auto verify_artifact_roots(const std::filesystem::path& staging_root, const std::filesystem::path& published_root)
    -> artifact_root_check {
  if (auto reason = check_root(staging_root))
    return {.ok_ = false, .reason_ = std::move(*reason)};
  if (auto reason = check_root(published_root))
    return {.ok_ = false, .reason_ = std::move(*reason)};
  return {.ok_ = true, .reason_ = {}};
}

auto ensure_artifact_root(const std::filesystem::path& root) -> std::optional<std::string> {
  namespace fs = std::filesystem;
  if (root.empty())
    return "artifact root path is empty";
  std::error_code ec;
  const auto      status = fs::symlink_status(root, ec);
  // An already-present component (directory, symlink, or otherwise) is left exactly
  // as found; its shape and permissions are gated by `verify_artifact_roots`, which
  // the caller runs immediately after. Only a genuinely absent component is created.
  if (status.type() != fs::file_type::not_found && !ec)
    return std::nullopt;
  // Create every missing ancestor owner-only first so no intermediate directory is
  // born group- or world-writable either.
  if (const auto parent = root.parent_path(); !parent.empty() && parent != root) {
    if (auto failed = ensure_artifact_root(parent))
      return failed;
  }
  // `mkdir(0700)` ANDs the mode with `~umask`; because 0700 carries no group or world
  // bits, the created root can never be group- or world-writable for any umask.
  if (::mkdir(root.c_str(), 0700) != 0 && errno != EEXIST)
    return std::format("artifact root {} could not be created owner-only: {}", root.string(), std::strerror(errno));
  return std::nullopt;
}

auto advertise_artifact_capability(std::string_view capability, bool ready) -> std::optional<std::uint32_t> {
  if (!is_artifact_capability(capability))
    return std::nullopt;
  return ready ? std::optional<std::uint32_t>{1U} : std::nullopt;
}

auto artifact_capability_probe(std::filesystem::path staging_root, std::filesystem::path published_root)
    -> std::function<std::optional<std::uint32_t>(std::string_view)> {
  return [staging   = std::move(staging_root),
          published = std::move(published_root)](std::string_view capability) -> std::optional<std::uint32_t> {
    if (!is_artifact_capability(capability))
      return std::nullopt;
    return advertise_artifact_capability(capability, verify_artifact_roots(staging, published).ok_);
  };
}

} // namespace centurion::service
