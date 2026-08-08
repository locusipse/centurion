/**
 * @file
 * @brief Implements authorized workspace registration, selection, and removal.
 *
 * The service validates mode-specific paths and revisions, uses request ledgers for replay-safe mutations, and projects
 * durable workspace/grant state into the `centurion.v1` contract.
 * @see workspace_service.hpp
 * @see centurion.daemon.workspace_read
 */
#include "workspace_service.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <format>
#include <google/protobuf/any.pb.h>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

import centurion.crypto;
import centurion.store;

namespace centurion::service {
namespace {

constexpr auto maximum_page_size  = std::uint32_t{100};
constexpr auto default_page_size  = std::uint32_t{50};
constexpr auto maximum_name_bytes = std::size_t{256};
constexpr auto maximum_root_bytes = std::size_t{4096};

constexpr auto is_lower_hex(char value) noexcept -> bool {
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

constexpr auto is_uuid_v7(std::string_view value) noexcept -> bool {
  if (value.size() != 36U || value[8] != '-' || value[13] != '-' || value[14] != '7' || value[18] != '-' ||
      (value[19] != '8' && value[19] != '9' && value[19] != 'a' && value[19] != 'b') || value[23] != '-')
    return false;
  for (std::size_t index = 0; index < value.size(); ++index)
    if (index != 8U && index != 13U && index != 18U && index != 23U && !is_lower_hex(value[index]))
      return false;
  return true;
}

auto valid_utf8(std::string_view value) noexcept -> bool {
  std::size_t index{};
  while (index < value.size()) {
    const auto    lead = static_cast<unsigned char>(value[index]);
    std::size_t   width{};
    std::uint32_t codepoint{};
    if (lead <= 0x7fU) {
      width     = 1U;
      codepoint = lead;
    } else if (lead >= 0xc2U && lead <= 0xdfU) {
      width     = 2U;
      codepoint = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
      width     = 3U;
      codepoint = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
      width     = 4U;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + width > value.size())
      return false;
    for (std::size_t offset = 1U; offset < width; ++offset) {
      const auto continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U)
        return false;
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) || (width == 4U && codepoint < 0x10000U) ||
        codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU))
      return false;
    index += width;
  }
  return true;
}

auto wire_error_code(error_code code) -> std::string {
  switch (code) {
  case error_code::unauthenticated:
    return "unauthenticated";
  case error_code::permission_denied:
    return "permission_denied";
  case error_code::invalid_argument:
    return "invalid_argument";
  case error_code::not_found:
    return "not_found";
  case error_code::conflict:
    return "conflict";
  case error_code::aborted:
    return "aborted";
  case error_code::failed_precondition:
    return "failed_precondition";
  case error_code::resource_exhausted:
    return "resource_exhausted";
  case error_code::unavailable:
    return "unavailable";
  case error_code::deadline_exceeded:
    return "deadline_exceeded";
  case error_code::already_exists:
    return "already_exists";
  case error_code::cancelled:
    return "cancelled";
  case error_code::internal:
    return "internal";
  }
  std::unreachable();
}

auto typed_error(error_code code, std::string message, ::centurion::v1::WorkspaceFailureReason reason,
                 std::optional<std::string_view> workspace_id, std::optional<std::uint64_t> revision) -> error;

auto replay_error(const store::rpc_failure_outcome& failure) -> error {
  const auto code = failure.error_code_ == "unauthenticated"       ? error_code::unauthenticated
                    : failure.error_code_ == "permission_denied"   ? error_code::permission_denied
                    : failure.error_code_ == "invalid_argument"    ? error_code::invalid_argument
                    : failure.error_code_ == "not_found"           ? error_code::not_found
                    : failure.error_code_ == "conflict"            ? error_code::conflict
                    : failure.error_code_ == "aborted"             ? error_code::aborted
                    : failure.error_code_ == "failed_precondition" ? error_code::failed_precondition
                    : failure.error_code_ == "resource_exhausted"  ? error_code::resource_exhausted
                    : failure.error_code_ == "unavailable"         ? error_code::unavailable
                    : failure.error_code_ == "deadline_exceeded"   ? error_code::deadline_exceeded
                    : failure.error_code_ == "cancelled"           ? error_code::cancelled
                                                                   : error_code::internal;
  if (failure.error_message_ == "workspace remains selected or has an active turn")
    return typed_error(code, failure.error_message_, ::centurion::v1::WORKSPACE_FAILURE_REASON_ACTIVE_SELECTION, std::nullopt,
                       std::nullopt);
  if (failure.error_message_ == "workspace selection is fenced by an active turn")
    return typed_error(code, failure.error_message_, ::centurion::v1::WORKSPACE_FAILURE_REASON_ACTIVE_TURN, std::nullopt,
                       std::nullopt);
  if (failure.error_message_ == "workspace revision does not match")
    return typed_error(code, failure.error_message_, ::centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH, std::nullopt,
                       std::nullopt);
  // The grant fence is a distinct message from the workspace fence above precisely
  // so this replay mapping can tell them apart; both carry REVISION_MISMATCH, and
  // which revision the reason is about is decided by the method, not by the reason.
  if (failure.error_message_ == "workspace grant revision does not match")
    return typed_error(code, failure.error_message_, ::centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH, std::nullopt,
                       std::nullopt);
  if (failure.error_message_ == "workspace is not active")
    return typed_error(code, failure.error_message_, ::centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE, std::nullopt,
                       std::nullopt);
  if (failure.error_message_ == "workspace does not exist" || failure.error_message_ == "workspace or console does not exist")
    return typed_error(code, failure.error_message_, ::centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE, std::nullopt,
                       std::nullopt);
  return {code, failure.error_message_};
}

auto store_error(store::error failure) -> error {
  switch (failure.code()) {
  case store::error_code::invalid_configuration:
  case store::error_code::invalid_data:
    return {error_code::invalid_argument, "workspace request is invalid"};
  case store::error_code::not_found:
    return {error_code::not_found, "workspace does not exist"};
  case store::error_code::already_exists:
    return {error_code::already_exists, "workspace already exists"};
  case store::error_code::conflict:
    return {error_code::conflict, "workspace state changed or remains in use"};
  case store::error_code::invalid_state:
    return {error_code::failed_precondition, "workspace operation is not available"};
  case store::error_code::closed:
  case store::error_code::sqlite:
  case store::error_code::io:
  case store::error_code::invalid_migration:
  case store::error_code::sequence_gap:
  case store::error_code::checksum_mismatch:
  case store::error_code::missing_migration:
  case store::error_code::dirty_migration:
    return {error_code::internal, "workspace operation failed"};
  }
  std::unreachable();
}

// `WorkspaceErrorDetail::required_capability` is deliberately never set here.
// Capability refusals are produced at the gate by
// `rpc_semantics.cpp::capability_refusal`, which runs before this service is
// reached, so no failure that reaches `typed_error` names a required
// capability.
auto typed_error(error_code code, std::string message, ::centurion::v1::WorkspaceFailureReason reason,
                 std::optional<std::string_view> workspace_id = std::nullopt,
                 std::optional<std::uint64_t> revision = std::nullopt) -> error {
  ::centurion::v1::WorkspaceErrorDetail detail;
  detail.set_reason(reason);
  if (workspace_id)
    detail.set_workspace_id(*workspace_id);
  if (revision)
    detail.set_current_revision(*revision);
  ::google::protobuf::Any packed;
  if (!packed.PackFrom(detail))
    return {error_code::internal, "workspace error detail serialization failed"};
  return {code, std::move(message), std::move(packed)};
}

auto protobuf_timestamp(store::timestamp value) -> ::google::protobuf::Timestamp {
  const auto                    seconds = std::chrono::floor<std::chrono::seconds>(value);
  ::google::protobuf::Timestamp result;
  result.set_seconds(seconds.time_since_epoch().count());
  result.set_nanos(static_cast<std::int32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(value - seconds).count()));
  return result;
}

auto protobuf_workspace(const store::workspace& value) -> ::centurion::v1::Workspace {
  ::centurion::v1::Workspace result;
  result.set_id(value.id_);
  result.set_revision(value.revision_);
  if (value.display_name_)
    result.set_display_name(*value.display_name_);
  switch (value.status_) {
  case store::workspace_status::registering:
    result.set_status(::centurion::v1::WORKSPACE_STATUS_REGISTERING);
    break;
  case store::workspace_status::active:
    result.set_status(::centurion::v1::WORKSPACE_STATUS_ACTIVE);
    break;
  case store::workspace_status::unavailable:
    result.set_status(::centurion::v1::WORKSPACE_STATUS_UNAVAILABLE);
    break;
  case store::workspace_status::disabling:
    result.set_status(::centurion::v1::WORKSPACE_STATUS_DISABLING);
    break;
  case store::workspace_status::disabled:
    result.set_status(::centurion::v1::WORKSPACE_STATUS_DISABLED);
    break;
  }
  result.set_registration_mode(value.registration_mode_ == store::workspace_registration_mode::host_native
                                   ? ::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE
                                   : ::centurion::v1::WORKSPACE_REGISTRATION_MODE_INSTALLED_STACK);
  result.set_mount_mode(value.mount_mode_ == store::workspace_mount_mode::read_only
                            ? ::centurion::v1::WORKSPACE_MOUNT_MODE_READ_ONLY
                            : ::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);
  *result.mutable_created_at() = protobuf_timestamp(value.created_at_);
  *result.mutable_updated_at() = protobuf_timestamp(value.updated_at_);
  return result;
}

auto protobuf_capability(store::workspace_capability value) -> ::centurion::v1::WorkspaceCapability {
  switch (value) {
  case store::workspace_capability::filesystem_workspace_read:
    return ::centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ;
  case store::workspace_capability::filesystem_workspace_write:
    return ::centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE;
  case store::workspace_capability::git_local_read:
    return ::centurion::v1::WORKSPACE_CAPABILITY_GIT_LOCAL_READ;
  case store::workspace_capability::process_build:
    return ::centurion::v1::WORKSPACE_CAPABILITY_PROCESS_BUILD;
  case store::workspace_capability::process_project_script:
    return ::centurion::v1::WORKSPACE_CAPABILITY_PROCESS_PROJECT_SCRIPT;
  case store::workspace_capability::process_test:
    return ::centurion::v1::WORKSPACE_CAPABILITY_PROCESS_TEST;
  }
  std::unreachable();
}

// The wire enum is closed precisely so an unrecognized capability is refused here,
// at the contract boundary, rather than reaching the durable set validator. Note
// that `WORKSPACE_CAPABILITY_UNSPECIFIED` is a *declared* value, so the generic
// unknown-enum check in `validate_rpc_request` admits it; refusing zero is this
// function's job and is the reachable half of `UNKNOWN_CAPABILITY`.
auto store_capability(::centurion::v1::WorkspaceCapability value) -> std::optional<store::workspace_capability> {
  switch (value) {
  case ::centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ:
    return store::workspace_capability::filesystem_workspace_read;
  case ::centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE:
    return store::workspace_capability::filesystem_workspace_write;
  case ::centurion::v1::WORKSPACE_CAPABILITY_GIT_LOCAL_READ:
    return store::workspace_capability::git_local_read;
  case ::centurion::v1::WORKSPACE_CAPABILITY_PROCESS_BUILD:
    return store::workspace_capability::process_build;
  case ::centurion::v1::WORKSPACE_CAPABILITY_PROCESS_PROJECT_SCRIPT:
    return store::workspace_capability::process_project_script;
  case ::centurion::v1::WORKSPACE_CAPABILITY_PROCESS_TEST:
    return store::workspace_capability::process_test;
  default:
    return std::nullopt;
  }
}

auto protobuf_workspace_grant(const store::workspace_grant& value) -> ::centurion::v1::WorkspaceGrant {
  ::centurion::v1::WorkspaceGrant result;
  result.set_id(value.id_);
  result.set_workspace_id(value.workspace_id_);
  result.set_principal(value.principal_);
  // The store hands back the durable set, which migration 0023 guarantees sorted
  // and unique, so the wire's "reported sorted and unique" promise is carried
  // rather than re-established here.
  for (const auto capability : value.capabilities_)
    result.add_capabilities(protobuf_capability(capability));
  result.set_revision(value.revision_);
  result.set_status(value.active_ ? ::centurion::v1::WORKSPACE_GRANT_STATUS_ACTIVE
                                  : ::centurion::v1::WORKSPACE_GRANT_STATUS_REVOKED);
  *result.mutable_created_at() = protobuf_timestamp(value.created_at_);
  if (value.expires_at_)
    *result.mutable_expires_at() = protobuf_timestamp(*value.expires_at_);
  if (value.revoked_at_)
    *result.mutable_revoked_at() = protobuf_timestamp(*value.revoked_at_);
  return result;
}

// Screen one requested capability set against the closed wire vocabulary and the
// durable read-elevation rule, before any of it reaches the store.
//
// Both refusals exist because the alternatives are worse. An unknown capability
// reaching the durable validator would surface as an opaque constraint failure with
// no reason a client could act on. An unelevated set — a filesystem or process
// capability without `filesystem.workspace.read` — would likewise be refused by the
// 0023 trigger, but the *reason* is a policy a caller can fix by adding read, so it
// is named. `["git.local.read"]` is the one legal set without read, because Git
// inspection is neither a filesystem nor a process capability.
//
// Duplicates and ordering are canonicalized rather than refused: the repeated field
// is a set.
auto requested_capabilities(const ::google::protobuf::RepeatedField<int>& capabilities)
    -> std::expected<std::vector<store::workspace_capability>, error> {
  std::vector<store::workspace_capability> result;
  for (const auto value : capabilities) {
    const auto mapped = store_capability(static_cast<::centurion::v1::WorkspaceCapability>(value));
    if (!mapped)
      return std::unexpected(typed_error(error_code::invalid_argument, "workspace capability is outside the closed vocabulary",
                                         ::centurion::v1::WORKSPACE_FAILURE_REASON_UNKNOWN_CAPABILITY));
    result.push_back(*mapped);
  }
  std::ranges::sort(result);
  const auto duplicates = std::ranges::unique(result);
  result.erase(duplicates.begin(), duplicates.end());
  const auto elevated = std::ranges::contains(result, store::workspace_capability::filesystem_workspace_read);
  const auto inspection_only =
      result.size() == 1U && result.front() == store::workspace_capability::git_local_read;
  if (!elevated && !inspection_only)
    return std::unexpected(typed_error(error_code::invalid_argument,
                                       "capability set requires filesystem.workspace.read",
                                       ::centurion::v1::WORKSPACE_FAILURE_REASON_CAPABILITY_ELEVATION_REQUIRED));
  return result;
}

auto hex_encode(std::string_view bytes) -> std::string {
  constexpr char digits[] = "0123456789abcdef";
  std::string    result(bytes.size() * 2U, '0');
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    const auto byte         = static_cast<unsigned char>(bytes[index]);
    result[index * 2U]      = digits[byte >> 4U];
    result[index * 2U + 1U] = digits[byte & 0x0fU];
  }
  return result;
}

auto hex_decode(std::string_view value) -> std::optional<std::string> {
  if (value.size() % 2U != 0U)
    return std::nullopt;
  const auto nibble = [](char character) -> int {
    if (character >= '0' && character <= '9')
      return character - '0';
    if (character >= 'a' && character <= 'f')
      return character - 'a' + 10;
    return -1;
  };
  std::string result(value.size() / 2U, '\0');
  for (std::size_t index = 0; index < result.size(); ++index) {
    const auto high = nibble(value[index * 2U]);
    const auto low  = nibble(value[index * 2U + 1U]);
    if (high < 0 || low < 0)
      return std::nullopt;
    result[index] = static_cast<char>((high << 4) | low);
  }
  return result;
}

template <typename Response>
auto replay_response(std::string_view payload) -> std::expected<Response, error> {
  auto     bytes = hex_decode(payload);
  Response response;
  if (!bytes || !response.ParseFromString(*bytes))
    return std::unexpected(error(error_code::internal, "durable workspace response is malformed"));
  return response;
}

template <typename Response>
auto durable_outcome(std::string response_type, const Response& response)
    -> std::expected<store::rpc_success_outcome, store::rpc_failure_outcome> {
  std::string bytes;
  if (!response.SerializeToString(&bytes))
    return std::unexpected(
        store::rpc_failure_outcome{.error_code_ = "internal", .error_message_ = "workspace response serialization failed"});
  return store::rpc_success_outcome{.response_type_ = std::move(response_type), .response_payload_ = hex_encode(bytes)};
}

auto durable_failure(const error& failure) -> store::rpc_failure_outcome {
  return {.error_code_ = wire_error_code(failure.code()), .error_message_ = std::string(failure.message())};
}

template <typename Request>
auto semantic_identity(const Request& request, std::string_view principal, std::string_view method)
    -> store::rpc_request_identity {
  Request semantic = request;
  semantic.clear_request_id();
  return {.principal_      = std::string(principal),
          .request_id_     = request.request_id(),
          .api_version_    = "centurion.v1",
          .service_        = "centurion.v1.WorkspaceService",
          .method_         = std::string(method),
          .request_sha256_ = semantic_sha256(semantic.SerializeAsString())};
}

auto parse_offset(std::string_view token) -> std::expected<std::size_t, error> {
  if (token.empty())
    return 0U;
  constexpr std::string_view prefix{"ws1."};
  if (!token.starts_with(prefix))
    return std::unexpected(error(error_code::invalid_argument, "workspace page token is invalid"));
  token.remove_prefix(prefix.size());
  std::size_t value{};
  const auto [end, code] = std::from_chars(token.data(), token.data() + token.size(), value);
  if (code != std::errc{} || end != token.data() + token.size())
    return std::unexpected(error(error_code::invalid_argument, "workspace page token is invalid"));
  return value;
}

auto requested_status(const ::centurion::v1::ListWorkspacesRequest& request, const store::workspace& value)
    -> std::expected<bool, error> {
  if (request.statuses().empty())
    return true;
  for (const auto status : request.statuses()) {
    if (status < ::centurion::v1::WORKSPACE_STATUS_REGISTERING || status > ::centurion::v1::WORKSPACE_STATUS_DISABLED)
      return std::unexpected(error(error_code::invalid_argument, "workspace status filter is unspecified or unknown"));
    const auto matches =
        (status == ::centurion::v1::WORKSPACE_STATUS_REGISTERING && value.status_ == store::workspace_status::registering) ||
        (status == ::centurion::v1::WORKSPACE_STATUS_ACTIVE && value.status_ == store::workspace_status::active) ||
        (status == ::centurion::v1::WORKSPACE_STATUS_UNAVAILABLE && value.status_ == store::workspace_status::unavailable) ||
        (status == ::centurion::v1::WORKSPACE_STATUS_DISABLING && value.status_ == store::workspace_status::disabling) ||
        (status == ::centurion::v1::WORKSPACE_STATUS_DISABLED && value.status_ == store::workspace_status::disabled);
    if (matches)
      return true;
  }
  return false;
}

} // namespace

workspace_service::workspace_service(store::workspace_repository& workspaces, store::rpc_request_repository& requests,
                                     clock_source clock)
    : _workspaces(std::addressof(workspaces)), _requests(std::addressof(requests)), _clock(std::move(clock)) {
  if (!_clock)
    _clock = [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); };
}

auto workspace_service::register_workspace(const ::centurion::v1::RegisterWorkspaceRequest& request, std::string_view principal)
    -> std::expected<::centurion::v1::RegisterWorkspaceResponse, error> {
  const auto now = _clock();
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()))
    return std::unexpected(error(error_code::invalid_argument, "canonical request_id is required"));
  const auto fail = [&](error failure) -> std::expected<::centurion::v1::RegisterWorkspaceResponse, error> {
    return std::unexpected(std::move(failure));
  };
  if (!request.has_registration())
    return fail(typed_error(error_code::invalid_argument, "workspace registration is required",
                            ::centurion::v1::WORKSPACE_FAILURE_REASON_INVALID_ROOT));
  const auto& registration = request.registration();
  if (registration.canonical_host_path().empty() || registration.daemon_path().empty() ||
      registration.canonical_host_path().size() > maximum_root_bytes || registration.daemon_path().size() > maximum_root_bytes ||
      !valid_utf8(registration.canonical_host_path()) || !valid_utf8(registration.daemon_path()) ||
      (request.has_display_name() && (request.display_name().size() > maximum_name_bytes || !valid_utf8(request.display_name()))))
    return fail(typed_error(error_code::invalid_argument, "workspace root or display name is invalid",
                            ::centurion::v1::WORKSPACE_FAILURE_REASON_INVALID_ROOT));
  if (registration.mode() != ::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE &&
      registration.mode() != ::centurion::v1::WORKSPACE_REGISTRATION_MODE_INSTALLED_STACK)
    return fail(typed_error(error_code::invalid_argument, "workspace registration mode is invalid",
                            ::centurion::v1::WORKSPACE_FAILURE_REASON_INVALID_ROOT));
  if (registration.mount_mode() != ::centurion::v1::WORKSPACE_MOUNT_MODE_READ_ONLY &&
      registration.mount_mode() != ::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE)
    return fail(typed_error(error_code::invalid_argument, "workspace mount mode is invalid",
                            ::centurion::v1::WORKSPACE_FAILURE_REASON_INVALID_ROOT));

  static crypto::uuid_v7_source identifiers;
  const auto workspace_id = request.has_requested_workspace_id() ? request.requested_workspace_id() : identifiers();
  if (!is_uuid_v7(workspace_id) || (registration.mode() == ::centurion::v1::WORKSPACE_REGISTRATION_MODE_INSTALLED_STACK &&
                                    !request.has_requested_workspace_id()))
    return fail(typed_error(error_code::invalid_argument, "installed registration requires a canonical workspace identity",
                            ::centurion::v1::WORKSPACE_FAILURE_REASON_MAPPING_AUTHORITY_REQUIRED));
  std::error_code filesystem_error;
  const auto      daemon_root = std::filesystem::canonical(registration.daemon_path(), filesystem_error);
  if (filesystem_error || !std::filesystem::is_directory(daemon_root, filesystem_error))
    return fail(typed_error(error_code::invalid_argument, "daemon-visible workspace root is unavailable",
                            ::centurion::v1::WORKSPACE_FAILURE_REASON_INVALID_ROOT));
  auto host_root = std::filesystem::path(registration.canonical_host_path()).lexically_normal();
  if (!host_root.is_absolute())
    return fail(typed_error(error_code::invalid_argument, "workspace host root must be absolute",
                            ::centurion::v1::WORKSPACE_FAILURE_REASON_INVALID_ROOT));
  if (registration.mode() == ::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE) {
    const auto canonical_host = std::filesystem::canonical(host_root, filesystem_error);
    if (filesystem_error || canonical_host != daemon_root)
      return fail(typed_error(error_code::invalid_argument, "host-native roots must identify the same directory",
                              ::centurion::v1::WORKSPACE_FAILURE_REASON_MAPPING_MISMATCH));
    host_root = canonical_host;
  } else if (daemon_root != std::filesystem::path("/workspaces") / workspace_id) {
    return fail(typed_error(error_code::invalid_argument, "installed workspace mapping target does not match its identity",
                            ::centurion::v1::WORKSPACE_FAILURE_REASON_MAPPING_MISMATCH));
  }
  const auto key = std::format("registered:{}", semantic_sha256(std::format("{}\n{}\n{}", static_cast<int>(registration.mode()),
                                                                            host_root.string(), daemon_root.string())));
  auto       executed = _requests->execute(semantic_identity(request, principal, "RegisterWorkspace"), now, [&]() {
    auto created = _workspaces->register_root(
        {.id_                    = workspace_id,
         .grant_id_              = identifiers(),
         .workspace_key_         = key,
         .display_name_          = request.has_display_name() ? std::optional<std::string>{request.display_name()} : std::nullopt,
         .canonical_host_path_   = host_root.string(),
         .canonical_daemon_path_ = daemon_root.string(),
         .mount_mode_            = registration.mount_mode() == ::centurion::v1::WORKSPACE_MOUNT_MODE_READ_ONLY
                                       ? store::workspace_mount_mode::read_only
                                       : store::workspace_mount_mode::read_write,
         .registration_mode_     = registration.mode() == ::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE
                                       ? store::workspace_registration_mode::host_native
                                       : store::workspace_registration_mode::installed_stack,
         .owner_principal_       = std::string(principal),
         .created_at_            = now});
    if (!created)
      return std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>{
          std::unexpected(durable_failure(store_error(std::move(created.error()))))};
    ::centurion::v1::RegisterWorkspaceResponse response;
    *response.mutable_result()->mutable_workspace() = protobuf_workspace(created->workspace_);
    response.mutable_result()->set_achieved_state(created->workspace_.created_at_ != now);
    return durable_outcome("centurion.v1.RegisterWorkspaceResponse", response);
  });
  if (!executed)
    return std::unexpected(store_error(std::move(executed.error())));
  if (executed->replay_failure_)
    return std::unexpected(replay_error(*executed->replay_failure_));
  if (!executed->replay_payload_)
    return std::unexpected(error(error_code::internal, "durable workspace response is missing"));
  auto response = replay_response<::centurion::v1::RegisterWorkspaceResponse>(*executed->replay_payload_);
  if (response && !executed->executed_)
    response->mutable_result()->set_replayed(true);
  return response;
}

auto workspace_service::unregister_workspace(const ::centurion::v1::UnregisterWorkspaceRequest& request,
                                             std::string_view                                   principal)
    -> std::expected<::centurion::v1::UnregisterWorkspaceResponse, error> {
  const auto now = _clock();
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.workspace_id()) || request.expected_revision() == 0U)
    return std::unexpected(error(error_code::invalid_argument, "workspace unregister identifiers and revision are invalid"));
  auto executed = _requests->execute(semantic_identity(request, principal, "UnregisterWorkspace"), now, [&]() {
    auto current = _workspaces->get(principal, request.workspace_id());
    if (!current)
      return std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>{
          std::unexpected(durable_failure(store_error(std::move(current.error()))))};
    if (!*current)
      return std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>{std::unexpected(durable_failure(typed_error(
          error_code::not_found, "workspace does not exist", ::centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE)))};
    const bool achieved = (**current).status_ == store::workspace_status::disabled;
    if (!achieved && (**current).revision_ != request.expected_revision())
      return std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>{std::unexpected(durable_failure(typed_error(
          error_code::conflict, "workspace revision does not match", ::centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH,
          request.workspace_id(), (**current).revision_)))};
    auto result = std::move(**current);
    if (!achieved && result.status_ != store::workspace_status::disabling) {
      auto disabling =
          _workspaces->transition(principal, request.workspace_id(), result.revision_, store::workspace_status::disabling, now);
      if (!disabling)
        return std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>{std::unexpected(durable_failure(
            typed_error(error_code::conflict, "workspace remains selected or has an active turn",
                        ::centurion::v1::WORKSPACE_FAILURE_REASON_ACTIVE_SELECTION, request.workspace_id(), result.revision_)))};
      result = std::move(*disabling);
    }
    if (!achieved) {
      auto disabled =
          _workspaces->transition(principal, request.workspace_id(), result.revision_, store::workspace_status::disabled, now);
      if (!disabled)
        return std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>{
            std::unexpected(durable_failure(store_error(std::move(disabled.error()))))};
      result = std::move(*disabled);
    }
    ::centurion::v1::UnregisterWorkspaceResponse response;
    *response.mutable_result()->mutable_workspace() = protobuf_workspace(result);
    response.mutable_result()->set_achieved_state(achieved);
    return durable_outcome("centurion.v1.UnregisterWorkspaceResponse", response);
  });
  if (!executed)
    return std::unexpected(store_error(std::move(executed.error())));
  if (executed->replay_failure_)
    return std::unexpected(replay_error(*executed->replay_failure_));
  if (!executed->replay_payload_)
    return std::unexpected(error(error_code::internal, "durable workspace response is missing"));
  auto response = replay_response<::centurion::v1::UnregisterWorkspaceResponse>(*executed->replay_payload_);
  if (response && !executed->executed_)
    response->mutable_result()->set_replayed(true);
  return response;
}

auto workspace_service::list_workspaces(const ::centurion::v1::ListWorkspacesRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::ListWorkspacesResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  const auto page_size = request.page().page_size() == 0U ? default_page_size : request.page().page_size();
  if (page_size > maximum_page_size)
    return std::unexpected(error(error_code::resource_exhausted, "workspace page size exceeds the maximum"));
  auto offset = parse_offset(request.page().page_token());
  if (!offset)
    return std::unexpected(std::move(offset.error()));
  ::centurion::v1::ListWorkspacesResponse response;
  auto                                    cursor = *offset;
  bool                                    more   = false;
  while (response.workspaces_size() <= static_cast<int>(page_size)) {
    auto page = _workspaces->list(principal, cursor, 101U);
    if (!page)
      return std::unexpected(store_error(std::move(page.error())));
    if (page->empty())
      break;
    for (const auto& value : *page) {
      ++cursor;
      auto selected = requested_status(request, value);
      if (!selected)
        return std::unexpected(std::move(selected.error()));
      if (*selected) {
        if (response.workspaces_size() == static_cast<int>(page_size)) {
          more = true;
          break;
        }
        *response.add_workspaces() = protobuf_workspace(value);
      }
    }
    if (more || page->size() < 101U)
      break;
  }
  if (more)
    response.mutable_page()->set_next_page_token(std::format("ws1.{}", cursor - 1U));
  return response;
}

auto workspace_service::show_workspace(const ::centurion::v1::ShowWorkspaceRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::ShowWorkspaceResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.workspace_id()))
    return std::unexpected(error(error_code::invalid_argument, "workspace identity is invalid"));
  auto found = _workspaces->get(principal, request.workspace_id());
  if (!found)
    return std::unexpected(store_error(std::move(found.error())));
  if (!*found)
    return std::unexpected(
        typed_error(error_code::not_found, "workspace does not exist", ::centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE));
  ::centurion::v1::ShowWorkspaceResponse response;
  *response.mutable_workspace() = protobuf_workspace(**found);
  return response;
}

auto workspace_service::select_workspace(const ::centurion::v1::SelectWorkspaceRequest& request, std::string_view principal)
    -> std::expected<::centurion::v1::SelectWorkspaceResponse, error> {
  const auto now = _clock();
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.workspace_id()) ||
      request.expected_workspace_revision() == 0U)
    return std::unexpected(error(error_code::invalid_argument, "workspace selection identifiers and revision are invalid"));
  auto executed = _requests->execute(semantic_identity(request, principal, "SelectWorkspace"), now, [&]() {
    auto selected = _workspaces->select(principal, request.console_session_id(), request.workspace_id(),
                                        request.expected_workspace_revision(), now);
    if (!selected) {
      auto failure = typed_error(
          selected.error().code() == store::error_code::not_found ? error_code::not_found : error_code::conflict,
          selected.error().code() == store::error_code::not_found ? "workspace or console does not exist"
                                                                  : "workspace selection is fenced by an active turn",
          selected.error().code() == store::error_code::not_found ? ::centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE
                                                                  : ::centurion::v1::WORKSPACE_FAILURE_REASON_ACTIVE_TURN);
      return std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>{std::unexpected(durable_failure(failure))};
    }
    auto workspace = _workspaces->get(principal, selected->workspace_id_);
    if (!workspace || !*workspace)
      return std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>{
          std::unexpected(durable_failure(error(error_code::internal, "selected workspace projection is unavailable")))};
    ::centurion::v1::SelectWorkspaceResponse response;
    auto*                                    result     = response.mutable_result();
    auto*                                    projection = result->mutable_selection();
    projection->set_console_session_id(selected->console_session_id_);
    *projection->mutable_workspace() = protobuf_workspace(**workspace);
    projection->set_workspace_revision(selected->workspace_revision_);
    *projection->mutable_selected_at() = protobuf_timestamp(selected->selected_at_);
    *projection->mutable_updated_at()  = protobuf_timestamp(selected->updated_at_);
    result->set_achieved_state(selected->updated_at_ != now);
    return durable_outcome("centurion.v1.SelectWorkspaceResponse", response);
  });
  if (!executed)
    return std::unexpected(store_error(std::move(executed.error())));
  if (executed->replay_failure_)
    return std::unexpected(replay_error(*executed->replay_failure_));
  if (!executed->replay_payload_)
    return std::unexpected(error(error_code::internal, "durable workspace response is missing"));
  auto response = replay_response<::centurion::v1::SelectWorkspaceResponse>(*executed->replay_payload_);
  if (response && !executed->executed_)
    response->mutable_result()->set_replayed(true);
  return response;
}

namespace {

// Prove the caller may administer grants on this workspace at all.
//
// This is the same authorization the rest of the service uses: `get` returns a
// workspace only when the *caller* holds a grant on it, so a caller with no
// relationship to a workspace and a caller naming a workspace that does not exist
// are answered identically. That collapse is deliberate and is stated in
// protos/README.md — distinguishing them would let an unauthorized caller
// enumerate workspace identities.
//
// The subject of the grant is a different principal entirely and is not
// authorized here; it does not need to exist as a caller, and granting to it
// confers nothing until it authenticates.
auto authorize_grant_administration(store::workspace_repository& workspaces, std::string_view caller,
                                    std::string_view workspace_id) -> std::expected<store::workspace, error> {
  auto found = workspaces.get(caller, workspace_id);
  if (!found)
    return std::unexpected(store_error(std::move(found.error())));
  if (!*found)
    return std::unexpected(
        typed_error(error_code::not_found, "workspace does not exist", ::centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE));
  return std::move(**found);
}

// Refuse a stale expectation against the *grant's* revision.
//
// `WorkspaceErrorDetail.current_revision` is reused rather than duplicated, and on
// these two methods its subject is the grant, not the workspace — the only place in
// the contract where that is true. A client distinguishes the two by the method it
// called: `UnregisterWorkspace` and `SelectWorkspace` fence a workspace revision and
// report a workspace revision here, while `GrantWorkspaceCapabilities` and
// `RevokeWorkspaceCapabilities` fence a grant revision and report a grant revision.
// The two are never mixed within one response, and `workspace_id` in the detail
// names the workspace in both cases without ever being the subject of the number.
//
// Zero is a real value on these methods, not an absent one: it is reported when the
// subject holds no active grant, which the durable `revision > 0` CHECK makes
// unambiguous, and it is exactly the value the client should have sent.
auto fence_grant_revision(const std::optional<store::workspace_grant>& active, std::uint64_t expected,
                          std::string_view workspace_id) -> std::expected<std::uint64_t, error> {
  const auto observed = active ? active->revision_ : 0U;
  if (observed != expected)
    return std::unexpected(typed_error(error_code::conflict, "workspace grant revision does not match",
                                       ::centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH, workspace_id, observed));
  return observed;
}

} // namespace

auto workspace_service::grant_workspace_capabilities(const ::centurion::v1::GrantWorkspaceCapabilitiesRequest& request,
                                                     std::string_view                                          principal)
    -> std::expected<::centurion::v1::GrantWorkspaceCapabilitiesResponse, error> {
  const auto now = _clock();
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.workspace_id()) || request.principal().empty() ||
      request.principal().size() > 1024U || !valid_utf8(request.principal()))
    return std::unexpected(error(error_code::invalid_argument, "workspace grant identifiers are invalid"));
  // An empty set is an ordinary field violation, not a capability refusal: the wire
  // cannot express "holds nothing" as a set, because the durable CHECK requires one
  // to six elements. Withdrawing authority entirely is RevokeWorkspaceCapabilities.
  if (request.capabilities().empty())
    return std::unexpected(error(error_code::invalid_argument, "workspace grant requires at least one capability"));
  auto capabilities = requested_capabilities(request.capabilities());
  if (!capabilities)
    return std::unexpected(std::move(capabilities.error()));

  // Everything above is decided from the request bytes alone. Those checks are safe
  // ahead of the ledger because the semantic hash covers the same bytes, so a retry
  // of a recorded request can never reach a different answer here. Everything that
  // reads *state* — authorization, the active-root precondition, and the revision
  // fence — happens inside the callback, because `_requests->execute` is the only
  // thing that replays a recorded outcome: a state check ahead of it would refuse the
  // retry of a request that already succeeded, which is precisely the case the ledger
  // exists to answer.
  //
  // `current_revision` survives that move through `refused`, which the callback fills
  // with the full-fidelity typed error it also records in redacted form. The callback
  // runs only on a fresh admission, so `refused` holding a value *is* the signal that
  // this failure was decided now rather than replayed. A replayed failure falls
  // through to `replay_error`, which rebuilds the reason from the message and
  // deliberately carries no revision: the number described a state that no longer
  // holds by the time a replay reads it.
  static crypto::uuid_v7_source identifiers;
  std::optional<error>          refused;
  auto executed = _requests->execute(semantic_identity(request, principal, "GrantWorkspaceCapabilities"), now,
                                     [&]() -> std::expected<store::rpc_success_outcome, store::rpc_failure_outcome> {
    using outcome     = std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>;
    const auto refuse = [&refused](error failure) {
      refused = failure;
      return outcome{std::unexpected(durable_failure(failure))};
    };
    auto authorized = authorize_grant_administration(*_workspaces, principal, request.workspace_id());
    if (!authorized)
      return refuse(std::move(authorized.error()));
    if (authorized->status_ != store::workspace_status::active)
      return refuse(typed_error(error_code::failed_precondition, "workspace is not active",
                                ::centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE, request.workspace_id(), std::nullopt));
    auto active = _workspaces->find_active_grant(request.workspace_id(), request.principal());
    if (!active)
      return refuse(store_error(std::move(active.error())));
    if (auto fenced = fence_grant_revision(*active, request.expected_grant_revision(), request.workspace_id()); !fenced)
      return refuse(std::move(fenced.error()));

    auto granted = _workspaces->grant({.workspace_id_      = request.workspace_id(),
                                       .principal_         = request.principal(),
                                       .grant_id_          = identifiers(),
                                       .capabilities_      = *capabilities,
                                       .expected_revision_ = request.expected_grant_revision(),
                                       .changed_at_        = now});
    // The store's own re-proof of the same conditions. Both now run under one ledger
    // transaction, so this is a defence in depth rather than a race window; it stays
    // because the store owns its own invariants and must not depend on a caller
    // having checked them.
    //
    // An `invalid_data` refusal means the durable validator disagreed with the
    // boundary screening above, which the closed wire enum and the elevation check
    // are meant to make unreachable. It is mapped rather than asserted: one authority
    // decides what a legal set is, and that authority is the schema.
    if (!granted)
      return refuse(granted.error().code() == store::error_code::conflict
                        ? typed_error(error_code::conflict, "workspace grant revision does not match",
                                      ::centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH, request.workspace_id(),
                                      std::nullopt)
                    : granted.error().code() == store::error_code::invalid_state
                        ? typed_error(error_code::failed_precondition, "workspace is not active",
                                      ::centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE, request.workspace_id(), std::nullopt)
                        : store_error(std::move(granted.error())));
    ::centurion::v1::GrantWorkspaceCapabilitiesResponse response;
    *response.mutable_result()->mutable_grant() = protobuf_workspace_grant(granted->grant_);
    response.mutable_result()->set_achieved_state(granted->achieved_);
    return durable_outcome("centurion.v1.GrantWorkspaceCapabilitiesResponse", response);
  });
  if (!executed)
    return std::unexpected(store_error(std::move(executed.error())));
  if (executed->replay_failure_)
    return std::unexpected(refused ? std::move(*refused) : replay_error(*executed->replay_failure_));
  if (!executed->replay_payload_)
    return std::unexpected(error(error_code::internal, "durable workspace response is missing"));
  auto response = replay_response<::centurion::v1::GrantWorkspaceCapabilitiesResponse>(*executed->replay_payload_);
  if (response && !executed->executed_)
    response->mutable_result()->set_replayed(true);
  return response;
}

auto workspace_service::revoke_workspace_capabilities(const ::centurion::v1::RevokeWorkspaceCapabilitiesRequest& request,
                                                      std::string_view                                           principal)
    -> std::expected<::centurion::v1::RevokeWorkspaceCapabilitiesResponse, error> {
  const auto now = _clock();
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.workspace_id()) || request.principal().empty() ||
      request.principal().size() > 1024U || !valid_utf8(request.principal()))
    return std::unexpected(error(error_code::invalid_argument, "workspace revocation identifiers are invalid"));

  // Authorized and fenced inside the ledger, for the reason stated on the grant path:
  // a pre-ledger state check would refuse the retry of a revocation that already
  // succeeded, because the successful revocation is exactly what moves the live
  // revision away from what the retry still carries. `refused` carries the observed
  // revision out of a freshly decided refusal.
  std::optional<error> refused;
  auto executed = _requests->execute(semantic_identity(request, principal, "RevokeWorkspaceCapabilities"), now,
                                     [&]() -> std::expected<store::rpc_success_outcome, store::rpc_failure_outcome> {
    using outcome     = std::expected<store::rpc_success_outcome, store::rpc_failure_outcome>;
    const auto refuse = [&refused](error failure) {
      refused = failure;
      return outcome{std::unexpected(durable_failure(failure))};
    };
    auto authorized = authorize_grant_administration(*_workspaces, principal, request.workspace_id());
    if (!authorized)
      return refuse(std::move(authorized.error()));
    // Deliberately no active-workspace precondition, unlike granting. Withdrawing
    // authority must stay available on a root that is unavailable or being disabled;
    // refusing here would leave a grant standing precisely when an operator most wants
    // it gone.
    auto active = _workspaces->find_active_grant(request.workspace_id(), request.principal());
    if (!active)
      return refuse(store_error(std::move(active.error())));
    if (auto fenced = fence_grant_revision(*active, request.expected_grant_revision(), request.workspace_id()); !fenced)
      return refuse(std::move(fenced.error()));

    auto revoked =
        _workspaces->revoke_grant(request.workspace_id(), request.principal(), request.expected_grant_revision(), now);
    if (!revoked)
      return refuse(revoked.error().code() == store::error_code::conflict
                        ? typed_error(error_code::conflict, "workspace grant revision does not match",
                                      ::centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH, request.workspace_id(),
                                      std::nullopt)
                        : store_error(std::move(revoked.error())));
    ::centurion::v1::RevokeWorkspaceCapabilitiesResponse response;
    // `grant` is left unset when the subject has never held one: proto3 message
    // presence makes that distinguishable from a revoked grant with default fields,
    // which a repeated field could not express.
    if (revoked->grant_)
      *response.mutable_result()->mutable_grant() = protobuf_workspace_grant(*revoked->grant_);
    response.mutable_result()->set_achieved_state(revoked->achieved_);
    return durable_outcome("centurion.v1.RevokeWorkspaceCapabilitiesResponse", response);
  });
  if (!executed)
    return std::unexpected(store_error(std::move(executed.error())));
  if (executed->replay_failure_)
    return std::unexpected(refused ? std::move(*refused) : replay_error(*executed->replay_failure_));
  if (!executed->replay_payload_)
    return std::unexpected(error(error_code::internal, "durable workspace response is missing"));
  auto response = replay_response<::centurion::v1::RevokeWorkspaceCapabilitiesResponse>(*executed->replay_payload_);
  if (response && !executed->executed_)
    response->mutable_result()->set_replayed(true);
  return response;
}

} // namespace centurion::service
