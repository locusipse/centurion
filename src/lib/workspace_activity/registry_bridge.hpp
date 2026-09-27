/**
 * @file
 * @brief A Protobuf-free bridge from the registration activities to the workspace service.
 *
 * The workspace service speaks Protobuf, whose headers do not compile inside
 * a named module unit here, so the activities call these plain functions and
 * a separate, ordinary translation unit makes the service calls.
 */
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

namespace centurion::workspace_activity::bridge {

/** @brief What a registration or release produced. */
struct registry_result {
  std::string   workspace_id; /**< The workspace. */
  std::uint64_t revision{};   /**< Its revision after the call. */
  bool          replayed{};   /**< Whether the request id had already been served. */
};

/** @brief Why the service refused, as a stable code and its redacted message. */
struct registry_failure {
  std::string code;    /**< `invalid_root`, `unknown_workspace`, `conflict`, `failed_precondition` or `refused`. */
  std::string message; /**< The service's own diagnostic. */
};

/** @brief Register a host-native root for `owner` through RegisterWorkspace. */
auto register_root(const std::filesystem::path& database, const std::string& owner, const std::string& request_id,
                   const std::string& root, const std::optional<std::string>& display_name, bool read_only)
    -> std::expected<registry_result, registry_failure>;

/** @brief Disable `owner`'s workspace at `revision` through UnregisterWorkspace. */
auto unregister_root(const std::filesystem::path& database, const std::string& owner, const std::string& request_id,
                     const std::string& workspace_id, std::uint64_t revision) -> std::expected<registry_result, registry_failure>;

} // namespace centurion::workspace_activity::bridge
