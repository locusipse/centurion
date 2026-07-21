#include "artifact_readiness.hpp"

#include <format>
#include <system_error>
#include <utility>

namespace centurion::service {
namespace {

// Validate one confined root: absent is acceptable (created owner-only on demand),
// but an existing root must be a real directory that is not group- or world-writable.
// A symlink, a non-directory, or a writable-by-others root fails closed (ADR-0032).
auto check_root(const std::filesystem::path& root) -> std::optional<std::string> {
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto      status = fs::symlink_status(root, ec);
  const auto      type   = status.type();
  // An absent root is acceptable: the daemon creates it owner-only on demand. Treat
  // both the standard not_found result and an ENOENT error_code as "absent".
  if (type == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory)
    return std::nullopt;
  if (ec)
    return std::format("artifact root {} could not be inspected", root.string());
  if (type == fs::file_type::symlink)
    return std::format("artifact root {} is a symlink", root.string());
  if (type != fs::file_type::directory)
    return std::format("artifact root {} is not a directory", root.string());
  if ((status.permissions() & (fs::perms::group_write | fs::perms::others_write)) != fs::perms::none)
    return std::format("artifact root {} is group- or world-writable", root.string());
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

auto advertise_artifact_capability(std::string_view capability, bool ready) -> std::optional<std::uint32_t> {
  if (!is_artifact_capability(capability))
    return std::nullopt;
  return ready ? std::optional<std::uint32_t>{1U} : std::nullopt;
}

auto artifact_capability_probe(std::filesystem::path staging_root, std::filesystem::path published_root)
    -> std::function<std::optional<std::uint32_t>(std::string_view)> {
  return [staging = std::move(staging_root), published = std::move(published_root)](
             std::string_view capability) -> std::optional<std::uint32_t> {
    if (!is_artifact_capability(capability))
      return std::nullopt;
    return advertise_artifact_capability(capability, verify_artifact_roots(staging, published).ok_);
  };
}

} // namespace centurion::service
