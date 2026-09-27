/**
 * @file
 * @brief Implements authorized artifact metadata, upload, publication, and download.
 *
 * The service validates run ownership and resumable offsets, coordinates filesystem staging with durable repository
 * transitions, and streams bounded verified bytes through the shared RPC boundary.
 * @see artifact_service.hpp
 * @see artifact_reconcile.hpp
 */
#include "artifact_service.hpp"

#include "artifact_readiness.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

import centurion.crypto;
import centurion.store;

namespace centurion::service {
namespace {

constexpr auto kMaxMediaTypeBytes = std::size_t{255};
constexpr auto kDefaultPageSize   = std::uint32_t{50};
constexpr auto kMaxPageSize       = std::uint32_t{100};
// Bounded staging TTL boundary recorded on admission and enforced by
// `sweep_expired_staging`; the durable `expires_at` column carries it.
constexpr auto kStagingTtl = std::chrono::hours{24};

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

auto hex_decode(std::string_view value) -> std::string {
  const auto nibble = [](char character) -> int {
    if (character >= '0' && character <= '9')
      return character - '0';
    if (character >= 'a' && character <= 'f')
      return character - 'a' + 10;
    return -1;
  };
  std::string result(value.size() / 2U, '\0');
  for (std::size_t index = 0; index < result.size(); ++index)
    result[index] = static_cast<char>((nibble(value[index * 2U]) << 4) | nibble(value[index * 2U + 1U]));
  return result;
}

auto store_error(const store::error& failure) -> error {
  switch (failure.code()) {
  case store::error_code::exhausted:
    return {error_code::resource_exhausted, std::string(failure.message())};
  case store::error_code::invalid_configuration:
  case store::error_code::invalid_data:
    return {error_code::invalid_argument, "artifact request is invalid"};
  case store::error_code::not_found:
    return {error_code::not_found, "artifact does not exist"};
  case store::error_code::already_exists:
    return {error_code::already_exists, "artifact already exists"};
  case store::error_code::conflict:
    return {error_code::conflict, "artifact state changed concurrently"};
  case store::error_code::invalid_state:
    return {error_code::failed_precondition, "artifact operation is not available"};
  case store::error_code::closed:
  case store::error_code::sqlite:
  case store::error_code::io:
  case store::error_code::invalid_migration:
  case store::error_code::sequence_gap:
  case store::error_code::checksum_mismatch:
  case store::error_code::missing_migration:
  case store::error_code::dirty_migration:
    return {error_code::internal, "artifact operation failed"};
  }
  return {error_code::internal, "artifact operation failed"};
}

// The store surface distinguishes classified failures precisely (for example a
// stale generation as `failed_precondition`); preserve the classification while
// keeping the peer-visible message stable and non-leaking.
auto store_error_precise(const store::error& failure) -> error {
  switch (failure.code()) {
  case store::error_code::not_found:
    return {error_code::not_found, "artifact upload does not exist"};
  case store::error_code::conflict:
    return {error_code::conflict, std::string(failure.message())};
  case store::error_code::invalid_state:
    return {error_code::failed_precondition, std::string(failure.message())};
  default:
    return store_error(failure);
  }
}

auto not_found() -> error {
  return {error_code::not_found, "artifact does not exist"};
}

auto upload_not_found() -> error {
  return {error_code::not_found, "artifact upload does not exist"};
}

auto proto_timestamp(store::timestamp value) -> ::google::protobuf::Timestamp {
  const auto                    seconds = std::chrono::floor<std::chrono::seconds>(value);
  ::google::protobuf::Timestamp result;
  result.set_seconds(seconds.time_since_epoch().count());
  result.set_nanos(static_cast<std::int32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(value - seconds).count()));
  return result;
}

auto proto_kind(store::artifact_kind kind) -> ::centurion::v1::ArtifactKind {
  switch (kind) {
  case store::artifact_kind::text:
    return ::centurion::v1::ARTIFACT_KIND_TEXT;
  case store::artifact_kind::binary:
    return ::centurion::v1::ARTIFACT_KIND_BINARY;
  case store::artifact_kind::structured:
    return ::centurion::v1::ARTIFACT_KIND_STRUCTURED;
  }
  return ::centurion::v1::ARTIFACT_KIND_UNSPECIFIED;
}

auto kind_from_proto(::centurion::v1::ArtifactKind kind) -> std::optional<store::artifact_kind> {
  switch (kind) {
  case ::centurion::v1::ARTIFACT_KIND_TEXT:
    return store::artifact_kind::text;
  case ::centurion::v1::ARTIFACT_KIND_BINARY:
    return store::artifact_kind::binary;
  case ::centurion::v1::ARTIFACT_KIND_STRUCTURED:
    return store::artifact_kind::structured;
  default:
    return std::nullopt;
  }
}

auto proto_status(store::artifact_upload_status status) -> ::centurion::v1::ArtifactUploadStatus {
  switch (status) {
  case store::artifact_upload_status::staging:
    return ::centurion::v1::ARTIFACT_UPLOAD_STATUS_STAGING;
  case store::artifact_upload_status::committing:
    return ::centurion::v1::ARTIFACT_UPLOAD_STATUS_COMMITTING;
  case store::artifact_upload_status::committed:
    return ::centurion::v1::ARTIFACT_UPLOAD_STATUS_COMMITTED;
  case store::artifact_upload_status::aborted:
    return ::centurion::v1::ARTIFACT_UPLOAD_STATUS_ABORTED;
  case store::artifact_upload_status::expired:
    return ::centurion::v1::ARTIFACT_UPLOAD_STATUS_EXPIRED;
  case store::artifact_upload_status::failed:
    return ::centurion::v1::ARTIFACT_UPLOAD_STATUS_FAILED;
  }
  return ::centurion::v1::ARTIFACT_UPLOAD_STATUS_UNSPECIFIED;
}

void fill_artifact(::centurion::v1::Artifact& proto, const store::artifact_record& record) {
  proto.set_id(record.id_);
  proto.set_run_id(record.run_id_);
  if (record.workspace_id_)
    proto.set_workspace_id(*record.workspace_id_);
  proto.set_kind(proto_kind(record.kind_));
  proto.set_media_type(record.media_type_);
  proto.set_size_bytes(record.byte_size_);
  proto.mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  proto.mutable_digest()->set_value(hex_decode(record.content_sha256_));
  proto.set_chunk_size_bytes(record.chunk_size_);
  *proto.mutable_created_at() = proto_timestamp(record.created_at_);
  if (record.retention_expires_at_)
    *proto.mutable_retention_expires_at() = proto_timestamp(*record.retention_expires_at_);
  proto.set_audit_hold(record.audit_hold_);
}

void fill_upload(::centurion::v1::ArtifactUpload& proto, const store::artifact_upload& record) {
  proto.set_id(record.id_);
  proto.set_run_id(record.run_id_);
  if (record.workspace_id_)
    proto.set_workspace_id(*record.workspace_id_);
  proto.set_kind(proto_kind(record.kind_));
  proto.set_media_type(record.media_type_);
  proto.set_declared_size_bytes(record.declared_size_);
  proto.mutable_declared_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  proto.mutable_declared_digest()->set_value(hex_decode(record.declared_sha256_));
  proto.set_status(proto_status(record.status_));
  proto.set_generation(record.generation_);
  proto.set_committed_offset(record.committed_offset_);
  proto.set_chunk_size_bytes(record.chunk_size_);
  if (record.artifact_id_)
    proto.set_artifact_id(*record.artifact_id_);
  *proto.mutable_created_at() = proto_timestamp(record.created_at_);
  *proto.mutable_updated_at() = proto_timestamp(record.updated_at_);
  *proto.mutable_expires_at() = proto_timestamp(record.expires_at_);
}

// Validate one declared SHA-256 digest and return its lowercase-hex form.
auto declared_digest_hex(const ::centurion::v1::ArtifactDigest& digest) -> std::expected<std::string, error> {
  if (digest.algorithm() != ::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256 || digest.value().size() != 32U)
    return std::unexpected(error(error_code::invalid_argument, "artifact digest must be a 32-byte SHA-256 value"));
  return hex_encode(digest.value());
}

} // namespace

artifact_service::artifact_service(store::artifact_repository& artifacts, store::console_repository& consoles,
                                   std::filesystem::path staging_root, std::filesystem::path published_root,
                                   std::size_t artifact_chunk_bytes, std::uint64_t artifact_total_bytes, clock_source clock)
    : _artifacts(std::addressof(artifacts)), _consoles(std::addressof(consoles)), _artifact_chunk_bytes(artifact_chunk_bytes),
      _artifact_total_bytes(artifact_total_bytes), _clock(std::move(clock)) {
  std::error_code ignored;
  // Create the confined roots owner-only (0700) rather than at the umask default, so
  // a first boot under a permissive umask can never mint a group/world-writable root
  // (ADR-0032). Creation is best-effort here; the daemon's readiness path additionally
  // runs `verify_artifact_roots` after this so an unsafe pre-existing root fails closed.
  static_cast<void>(ensure_artifact_root(staging_root));
  static_cast<void>(ensure_artifact_root(published_root));
  _staging_root = std::filesystem::weakly_canonical(staging_root, ignored);
  if (_staging_root.empty())
    _staging_root = staging_root.lexically_normal();
  _published_root = std::filesystem::weakly_canonical(published_root, ignored);
  if (_published_root.empty())
    _published_root = published_root.lexically_normal();
  if (!_clock)
    _clock = [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); };
}

namespace {

// Confine one daemon-owned opaque object to its root: the key must be a canonical
// UUIDv7 (never a client path), the resolved path must stay directly under the
// root, and an existing object must be a regular file — a symlinked or replaced
// staging object fails closed (ADR-0032).
auto confine(const std::filesystem::path& root, std::string_view key) -> std::expected<std::filesystem::path, error> {
  if (!is_uuid_v7(key))
    return std::unexpected(error(error_code::internal, "confined object key is not a canonical identity"));
  auto candidate = (root / key).lexically_normal();
  if (candidate.parent_path() != root || candidate.filename() != std::filesystem::path(key))
    return std::unexpected(error(error_code::internal, "confined object escaped its root"));
  std::error_code ec;
  const auto      status = std::filesystem::symlink_status(candidate, ec);
  if (!ec && std::filesystem::exists(status) && !std::filesystem::is_regular_file(status))
    return std::unexpected(error(error_code::failed_precondition, "confined object is not a regular file"));
  return candidate;
}

auto create_empty(const std::filesystem::path& path) -> std::expected<void, error> {
  const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0)
    return std::unexpected(error(error_code::internal, "could not create the confined staging object"));
  ::close(fd);
  return {};
}

auto write_at(const std::filesystem::path& path, std::uint64_t offset, std::string_view data) -> std::expected<void, error> {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0)
    return std::unexpected(error(error_code::internal, "could not open the confined staging object"));
  std::size_t written = 0;
  while (written < data.size()) {
    const auto count = ::pwrite(fd, data.data() + written, data.size() - written, static_cast<off_t>(offset + written));
    if (count <= 0) {
      ::close(fd);
      return std::unexpected(error(error_code::internal, "could not write the confined staging object"));
    }
    written += static_cast<std::size_t>(count);
  }
  // Flush the bytes durably before the caller advances the durable offset.
  const bool synced = ::fsync(fd) == 0;
  ::close(fd);
  if (!synced)
    return std::unexpected(error(error_code::internal, "could not flush the confined staging object"));
  return {};
}

auto read_file(const std::filesystem::path& path) -> std::expected<std::string, error> {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return std::unexpected(error(error_code::internal, "could not open the confined object for reading"));
  std::string content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  if (input.bad())
    return std::unexpected(error(error_code::internal, "could not read the confined object"));
  return content;
}

// Read exactly `length` bytes from an already-open confined object at `offset`.
// Resident memory is bounded by `length`, so a caller streaming an artifact chunk
// by chunk never materializes more than one chunk regardless of the artifact size.
auto pread_exact(int fd, std::uint64_t offset, std::size_t length) -> std::expected<std::string, error> {
  std::string buffer(length, '\0');
  std::size_t filled = 0;
  while (filled < length) {
    const auto count = ::pread(fd, buffer.data() + filled, length - filled, static_cast<off_t>(offset + filled));
    if (count < 0)
      return std::unexpected(error(error_code::internal, "could not read the published artifact object"));
    if (count == 0)
      return std::unexpected(error(error_code::internal, "published artifact object ended before its recorded size"));
    filled += static_cast<std::size_t>(count);
  }
  return buffer;
}

// Size of a confined regular file. An absent object reports `nullopt`; a
// non-regular (symlinked or replaced) object fails closed as failed_precondition.
auto object_size(const std::filesystem::path& path) -> std::expected<std::optional<std::uint64_t>, error> {
  std::error_code ec;
  const auto      status = std::filesystem::symlink_status(path, ec);
  // A missing object is expected absent evidence, not an error (and some
  // platforms set `ec` alongside the not_found status), so check it first.
  if (status.type() == std::filesystem::file_type::not_found)
    return std::optional<std::uint64_t>{};
  if (ec)
    return std::unexpected(error(error_code::internal, "could not stat the confined staging object"));
  if (!std::filesystem::is_regular_file(status))
    return std::unexpected(error(error_code::failed_precondition, "confined staging object is not a regular file"));
  const auto size = std::filesystem::file_size(path, ec);
  if (ec)
    return std::unexpected(error(error_code::internal, "could not size the confined staging object"));
  return std::optional<std::uint64_t>{static_cast<std::uint64_t>(size)};
}

// Durably shorten a confined staging object to `size`, discarding uncommitted
// trailing bytes and flushing the change before the caller resumes it.
auto truncate_object(const std::filesystem::path& path, std::uint64_t size) -> std::expected<void, error> {
  if (::truncate(path.c_str(), static_cast<off_t>(size)) != 0)
    return std::unexpected(error(error_code::internal, "could not truncate the confined staging object"));
  const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0)
    return std::unexpected(error(error_code::internal, "could not reopen the confined staging object after truncation"));
  const bool synced = ::fsync(fd) == 0;
  ::close(fd);
  if (!synced)
    return std::unexpected(error(error_code::internal, "could not flush the confined staging object after truncation"));
  return {};
}

// True when a confined object is present, regular, exactly the declared size, and
// carries the declared digest. Absent or mismatched objects return false without
// error so the reconciler can fall through to other evidence.
auto object_matches(const std::filesystem::path& path, std::uint64_t declared_size, std::string_view declared_sha256)
    -> std::expected<bool, error> {
  auto size = object_size(path);
  if (!size)
    return std::unexpected(std::move(size.error()));
  if (!size->has_value() || **size != declared_size)
    return false;
  auto content = read_file(path);
  if (!content)
    return std::unexpected(std::move(content.error()));
  return crypto::sha256_hex(*content) == declared_sha256;
}

} // namespace

auto artifact_service::get_artifact(const ::centurion::v1::GetArtifactRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::GetArtifactResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.artifact_id()))
    return std::unexpected(error(error_code::invalid_argument, "console_session_id and artifact_id must be canonical UUIDv7"));
  auto found = _artifacts->linked_artifact(principal, request.console_session_id(), request.artifact_id());
  if (!found)
    return std::unexpected(store_error(found.error()));
  if (!*found)
    return std::unexpected(not_found());
  ::centurion::v1::GetArtifactResponse response;
  fill_artifact(*response.mutable_artifact(), **found);
  return response;
}

auto artifact_service::list_artifacts(const ::centurion::v1::ListArtifactsRequest& request, std::string_view principal) const
    -> std::expected<::centurion::v1::ListArtifactsResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.console_session_id()))
    return std::unexpected(error(error_code::invalid_argument, "console_session_id must be a canonical UUIDv7"));
  if (request.has_run_id() && !is_uuid_v7(request.run_id()))
    return std::unexpected(error(error_code::invalid_argument, "run_id filter must be a canonical UUIDv7"));
  if (request.has_workspace_id() && !is_uuid_v7(request.workspace_id()))
    return std::unexpected(error(error_code::invalid_argument, "workspace_id filter must be a canonical UUIDv7"));
  const auto page_size = request.page().page_size() == 0U ? kDefaultPageSize : request.page().page_size();
  if (page_size > kMaxPageSize)
    return std::unexpected(error(error_code::resource_exhausted, "artifact page size exceeds the maximum"));
  std::optional<std::string_view> after;
  if (!request.page().page_token().empty()) {
    if (!is_uuid_v7(request.page().page_token()))
      return std::unexpected(error(error_code::invalid_argument, "artifact page token is invalid"));
    after = request.page().page_token();
  }
  std::vector<store::artifact_kind> kinds;
  for (const auto value : request.kinds()) {
    auto mapped = kind_from_proto(static_cast<::centurion::v1::ArtifactKind>(value));
    if (!mapped)
      return std::unexpected(error(error_code::invalid_argument, "artifact kind filter is unspecified or unknown"));
    kinds.push_back(*mapped);
  }
  auto page = _artifacts->linked_artifacts_page(
      principal, request.console_session_id(),
      request.has_run_id() ? std::optional<std::string_view>{request.run_id()} : std::nullopt,
      request.has_workspace_id() ? std::optional<std::string_view>{request.workspace_id()} : std::nullopt, kinds, after,
      static_cast<std::size_t>(page_size) + 1U);
  if (!page)
    return std::unexpected(store_error(page.error()));
  ::centurion::v1::ListArtifactsResponse response;
  const bool                             more  = page->size() > page_size;
  const auto                             count = more ? static_cast<std::size_t>(page_size) : page->size();
  for (std::size_t index = 0; index < count; ++index)
    fill_artifact(*response.add_artifacts(), (*page)[index]);
  if (more)
    response.mutable_page()->set_next_page_token((*page)[count - 1U].id_);
  return response;
}

auto artifact_service::begin_artifact_upload(const ::centurion::v1::BeginArtifactUploadRequest& request,
                                             std::string_view                                   principal)
    -> std::expected<::centurion::v1::BeginArtifactUploadResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.run_id()))
    return std::unexpected(error(error_code::invalid_argument, "request_id, console_session_id, and run_id must be UUIDv7"));
  if (request.has_workspace_id() && !is_uuid_v7(request.workspace_id()))
    return std::unexpected(error(error_code::invalid_argument, "workspace_id must be a canonical UUIDv7"));
  auto kind = kind_from_proto(request.kind());
  if (!kind)
    return std::unexpected(error(error_code::invalid_argument, "artifact kind is unspecified or unknown"));
  if (request.media_type().empty() || request.media_type().size() > kMaxMediaTypeBytes)
    return std::unexpected(error(error_code::invalid_argument, "artifact media type is required and bounded"));
  if (request.size_bytes() > _artifact_total_bytes)
    return std::unexpected(error(error_code::invalid_argument, "artifact size exceeds the service limit"));
  auto digest = declared_digest_hex(request.digest());
  if (!digest)
    return std::unexpected(std::move(digest.error()));

  // Authorize the complete declaration before creating any durable staging:
  // the run must be linked through console_run_links to the owned console. A
  // missing, foreign, or unlinked identity projects as the same not-found.
  auto linked = _consoles->linked_run(principal, request.console_session_id(), request.run_id());
  if (!linked)
    return std::unexpected(store_error(linked.error()));
  if (!*linked)
    return std::unexpected(not_found());
  if (request.has_workspace_id()) {
    auto authorized =
        _consoles->authorizes_workspace(principal, request.console_session_id(), request.run_id(), request.workspace_id());
    if (!authorized)
      return std::unexpected(store_error(authorized.error()));
    if (!*authorized)
      return std::unexpected(not_found());
  }

  static crypto::uuid_v7_source identifiers;
  const auto                    upload_id = identifiers();
  const auto                    now       = _clock();
  auto                          admitted  = _artifacts->begin_upload(
      store::new_artifact_upload{
          .id_                 = upload_id,
          .principal_          = std::string(principal),
          .console_session_id_ = request.console_session_id(),
          .run_id_             = request.run_id(),
          .workspace_id_       = request.has_workspace_id() ? std::optional<std::string>{request.workspace_id()} : std::nullopt,
          .kind_               = *kind,
          .media_type_         = request.media_type(),
          .declared_size_      = request.size_bytes(),
          .declared_sha256_    = *digest,
          .temp_object_key_    = upload_id,
          .chunk_size_         = static_cast<std::uint32_t>(_artifact_chunk_bytes),
          .created_at_         = now,
          .expires_at_         = now + std::chrono::duration_cast<std::chrono::milliseconds>(kStagingTtl),
      },
      store::rpc_request_identity{.principal_      = std::string(principal),
                                  .request_id_     = request.request_id(),
                                  .api_version_    = "centurion.v1",
                                  .service_        = "centurion.v1.ArtifactService",
                                  .method_         = "BeginArtifactUpload",
                                  .request_sha256_ = crypto::sha256_hex(request.SerializeAsString())});
  if (!admitted) {
    if (admitted.error().code() == store::error_code::conflict)
      return std::unexpected(error(error_code::conflict, "request_id was already used for a different upload"));
    return std::unexpected(store_error(admitted.error()));
  }
  // Create the confined temp object only for a freshly admitted declaration; a
  // replay reuses the original object. A crash between the durable admission and
  // this create leaves an object-less staging row that startup reconciliation
  // (a `staging` row whose committed offset is zero and object absent) fails closed.
  if (!admitted->replayed_) {
    auto path = confine(_staging_root, admitted->upload_.temp_object_key_);
    if (!path)
      return std::unexpected(std::move(path.error()));
    if (auto created = create_empty(*path); !created)
      return std::unexpected(std::move(created.error()));
  }
  ::centurion::v1::BeginArtifactUploadResponse response;
  fill_upload(*response.mutable_upload(), admitted->upload_);
  response.set_replayed(admitted->replayed_);
  return response;
}

auto artifact_service::upload_artifact(const ::centurion::v1::UploadArtifactRequest& request, std::string_view principal)
    -> std::expected<::centurion::v1::UploadArtifactResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  // UploadArtifact is classified `offset_resume` (ADR-0032), not `request_ledger`: the
  // carried request identity correlates the chunk stream to its `BeginArtifactUpload`
  // ledger admission and the redacted RPC audit record, but exactly-once for the chunks
  // is realized by the committed-offset resume below, not by a per-chunk ledger row. A
  // request identity is therefore required for correlation, while a chunk that reuses it
  // is absorbed by the offset resume rather than deduped against a persisted id.
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.upload_id()))
    return std::unexpected(
        error(error_code::invalid_argument, "request_id, console_session_id, and upload_id must be canonical UUIDv7"));
  auto upload = _artifacts->linked_upload(principal, request.console_session_id(), request.upload_id());
  if (!upload)
    return std::unexpected(store_error(upload.error()));
  if (!*upload)
    return std::unexpected(upload_not_found());
  const auto& record = **upload;
  if (record.status_ != store::artifact_upload_status::staging)
    return std::unexpected(error(error_code::failed_precondition, "artifact upload is not accepting chunks"));
  if (request.generation() != record.generation_)
    return std::unexpected(error(error_code::failed_precondition, "artifact upload generation is stale"));
  const auto&       data = request.data();
  const std::size_t size = data.size();
  if (size == 0U)
    return std::unexpected(error(error_code::invalid_argument, "artifact chunk must carry content"));
  if (size > record.chunk_size_)
    return std::unexpected(error(error_code::invalid_argument, "artifact chunk exceeds the fixed chunk size"));
  if (request.offset() > std::numeric_limits<std::uint64_t>::max() - size)
    return std::unexpected(error(error_code::invalid_argument, "artifact chunk offset overflows"));
  const auto end_offset = request.offset() + size;

  // Committed-offset replay: a chunk fully below the durable offset is an exact
  // resume of already-flushed bytes and is acknowledged without rewriting.
  if (end_offset <= record.committed_offset_) {
    ::centurion::v1::UploadArtifactResponse response;
    fill_upload(*response.mutable_upload(), record);
    response.set_replayed(true);
    return response;
  }
  if (request.offset() != record.committed_offset_)
    return std::unexpected(error(error_code::invalid_argument, "artifact chunk offset is out of order or misaligned"));
  if (end_offset > record.declared_size_)
    return std::unexpected(error(error_code::invalid_argument, "artifact chunk overruns the declared size"));
  // Every non-final chunk must be exactly the fixed chunk size to keep offsets aligned.
  if (end_offset < record.declared_size_ && size != record.chunk_size_)
    return std::unexpected(error(error_code::invalid_argument, "a non-final artifact chunk must fill the fixed chunk size"));

  auto path = confine(_staging_root, record.temp_object_key_);
  if (!path)
    return std::unexpected(std::move(path.error()));
  if (auto written = write_at(*path, request.offset(), data); !written)
    return std::unexpected(std::move(written.error()));
  auto advanced = _artifacts->advance_offset(request.upload_id(), request.generation(), end_offset, _clock());
  if (!advanced)
    return std::unexpected(store_error_precise(advanced.error()));
  ::centurion::v1::UploadArtifactResponse response;
  fill_upload(*response.mutable_upload(), *advanced);
  response.set_replayed(false);
  return response;
}

auto artifact_service::get_artifact_upload(const ::centurion::v1::GetArtifactUploadRequest& request,
                                           std::string_view                                 principal) const
    -> std::expected<::centurion::v1::GetArtifactUploadResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.upload_id()))
    return std::unexpected(error(error_code::invalid_argument, "console_session_id and upload_id must be canonical UUIDv7"));
  auto upload = _artifacts->linked_upload(principal, request.console_session_id(), request.upload_id());
  if (!upload)
    return std::unexpected(store_error(upload.error()));
  if (!*upload)
    return std::unexpected(upload_not_found());
  ::centurion::v1::GetArtifactUploadResponse response;
  fill_upload(*response.mutable_upload(), **upload);
  return response;
}

auto artifact_service::commit_artifact_upload(const ::centurion::v1::CommitArtifactUploadRequest& request,
                                              std::string_view                                    principal)
    -> std::expected<::centurion::v1::CommitArtifactUploadResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.upload_id()))
    return std::unexpected(
        error(error_code::invalid_argument, "request_id, console_session_id, and upload_id must be canonical UUIDv7"));
  auto upload = _artifacts->linked_upload(principal, request.console_session_id(), request.upload_id());
  if (!upload)
    return std::unexpected(store_error(upload.error()));
  if (!*upload)
    return std::unexpected(upload_not_found());
  const auto& record = **upload;

  const auto respond = [&](const store::artifact_record& artifact,
                           bool achieved) -> std::expected<::centurion::v1::CommitArtifactUploadResponse, error> {
    ::centurion::v1::CommitArtifactUploadResponse response;
    fill_artifact(*response.mutable_artifact(), artifact);
    response.set_replayed(false);
    response.set_achieved_state(achieved);
    return response;
  };

  // Achieved-state idempotency: a repeated commit of an already-published upload
  // returns the same immutable artifact without republishing.
  if (record.status_ == store::artifact_upload_status::committed) {
    if (!record.artifact_id_)
      return std::unexpected(error(error_code::internal, "committed upload has no published artifact"));
    auto artifact = _artifacts->linked_artifact(principal, request.console_session_id(), *record.artifact_id_);
    if (!artifact || !*artifact)
      return std::unexpected(artifact ? error(error_code::internal, "published artifact is missing")
                                      : store_error(artifact.error()));
    return respond(**artifact, true);
  }
  // A `committing` upload is the durable crash window: a rename that failed mid-commit
  // (transient EIO/EXDEV) after `begin_committing` strands the row here until the next
  // startup reconcile. Recover it in-session by re-driving the SAME single-upload
  // reconciliation core startup uses (rename-if-needed + publish, or fail closed on
  // missing/ambiguous evidence) so a retry finishes it without a restart (ADR-0032),
  // never forking a second reconciliation path with different fail-closed rules.
  if (record.status_ == store::artifact_upload_status::committing) {
    artifact_reconciliation_summary summary;
    if (auto reconciled = reconcile_one_upload(record, summary); !reconciled)
      return std::unexpected(std::move(reconciled.error()));
    auto refreshed = _artifacts->linked_upload(principal, request.console_session_id(), request.upload_id());
    if (!refreshed)
      return std::unexpected(store_error(refreshed.error()));
    if (!*refreshed)
      return std::unexpected(upload_not_found());
    const auto& recovered = **refreshed;
    // Reconciliation either published the artifact or failed the upload closed on
    // missing/ambiguous evidence; only a now-`committed` row yields a published artifact.
    if (recovered.status_ != store::artifact_upload_status::committed || !recovered.artifact_id_)
      return std::unexpected(error(error_code::failed_precondition, "artifact upload could not be recovered for commit"));
    auto artifact = _artifacts->linked_artifact(principal, request.console_session_id(), *recovered.artifact_id_);
    if (!artifact || !*artifact)
      return std::unexpected(artifact ? error(error_code::internal, "recovered artifact is missing")
                                      : store_error(artifact.error()));
    return respond(**artifact, true);
  }
  // Any other non-`staging` state (aborted, expired, failed) cannot be committed.
  if (record.status_ != store::artifact_upload_status::staging)
    return std::unexpected(error(error_code::failed_precondition, "artifact upload cannot be committed from its current state"));
  if (request.generation() != record.generation_)
    return std::unexpected(error(error_code::failed_precondition, "artifact upload generation is stale"));
  if (record.committed_offset_ != record.declared_size_)
    return std::unexpected(error(error_code::failed_precondition, "artifact upload is not fully staged"));

  auto staging = confine(_staging_root, record.temp_object_key_);
  if (!staging)
    return std::unexpected(std::move(staging.error()));
  std::error_code ec;
  const auto      size = std::filesystem::file_size(*staging, ec);
  if (ec || size != record.declared_size_)
    return std::unexpected(error(error_code::failed_precondition, "staged content size does not match the declaration"));
  auto content = read_file(*staging);
  if (!content)
    return std::unexpected(std::move(content.error()));
  if (crypto::sha256_hex(*content) != record.declared_sha256_)
    return std::unexpected(error(error_code::failed_precondition, "staged content digest does not match the declaration"));

  // Pre-allocate the published identity BEFORE the fence so it can be durably
  // recorded as the rename target; startup reconciliation resolves it if a crash
  // interrupts the window between the rename and the publication transaction.
  static crypto::uuid_v7_source identifiers;
  const auto                    artifact_id = identifiers();

  // Generation-fence publication (status staging -> committing) and persist the
  // pre-allocated rename target. Everything past this point up to the writer
  // transaction below is the crash window startup reconciliation closes.
  if (auto committing = _artifacts->begin_committing(request.upload_id(), request.generation(), artifact_id, _clock());
      !committing)
    return std::unexpected(store_error_precise(committing.error()));

  auto published = confine(_published_root, artifact_id);
  if (!published)
    return std::unexpected(std::move(published.error()));
  // The filesystem atomic rename occurs OUTSIDE the SQLite writer transaction
  // (ADR-0032). Startup reconciliation completes a rename that finished before the
  // transaction below could commit.
  std::filesystem::rename(*staging, *published, ec);
  if (ec)
    return std::unexpected(error(error_code::internal, "could not publish the staged artifact object"));

  const auto now     = _clock();
  auto       outcome = _artifacts->publish(request.upload_id(), request.generation(),
                                           store::new_published_artifact{
                                               .id_             = artifact_id,
                                               .run_id_         = record.run_id_,
                                               .workspace_id_   = record.workspace_id_,
                                               .kind_           = record.kind_,
                                               .title_          = record.media_type_,
                                               .storage_uri_    = std::format("managed_file:{}", artifact_id),
                                               .content_sha256_ = record.declared_sha256_,
                                               .byte_size_      = record.declared_size_,
                                               .media_type_     = record.media_type_,
                                               .chunk_size_     = record.chunk_size_,
                                               .created_at_     = now,
                                           },
                                           now);
  if (!outcome)
    return std::unexpected(store_error_precise(outcome.error()));
  auto artifact = _artifacts->linked_artifact(principal, request.console_session_id(), artifact_id);
  if (!artifact || !*artifact)
    return std::unexpected(artifact ? error(error_code::internal, "published artifact is missing")
                                    : store_error(artifact.error()));
  return respond(**artifact, false);
}

auto artifact_service::abort_artifact_upload(const ::centurion::v1::AbortArtifactUploadRequest& request,
                                             std::string_view                                   principal)
    -> std::expected<::centurion::v1::AbortArtifactUploadResponse, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.upload_id()))
    return std::unexpected(
        error(error_code::invalid_argument, "request_id, console_session_id, and upload_id must be canonical UUIDv7"));
  auto upload = _artifacts->linked_upload(principal, request.console_session_id(), request.upload_id());
  if (!upload)
    return std::unexpected(store_error(upload.error()));
  if (!*upload)
    return std::unexpected(upload_not_found());
  const auto temp_object_key = (**upload).temp_object_key_;
  auto       outcome         = _artifacts->abort_upload(request.upload_id(), request.generation(), _clock());
  if (!outcome)
    return std::unexpected(store_error_precise(outcome.error()));
  // Remove only this upload's owned confined temp object; idempotent on a repeat.
  if (auto path = confine(_staging_root, temp_object_key)) {
    std::error_code ec;
    std::filesystem::remove(*path, ec);
  }
  ::centurion::v1::AbortArtifactUploadResponse response;
  fill_upload(*response.mutable_upload(), outcome->upload_);
  response.set_replayed(false);
  response.set_achieved_state(outcome->replayed_);
  return response;
}

auto artifact_service::reconcile_one_upload(const store::artifact_upload& upload, artifact_reconciliation_summary& summary)
    -> std::expected<void, error> {
  // Mark this upload failed under its generation fence; the sole fail-closed action.
  const auto fail_closed = [&]() -> std::expected<void, error> {
    if (auto failed = _artifacts->fail_upload(upload.id_, upload.generation_, _clock()); !failed)
      return std::unexpected(store_error_precise(failed.error()));
    ++summary.failed_closed_;
    return {};
  };

  // Finish an interrupted publication from a verified object, exactly as commit
  // does, so a reconciled artifact is byte-identical to a normally published one.
  const auto finish_publication = [&]() -> std::expected<void, error> {
    const auto now       = _clock();
    auto       published = _artifacts->publish(upload.id_, upload.generation_,
                                               store::new_published_artifact{
                                                   .id_             = *upload.commit_object_key_,
                                                   .run_id_         = upload.run_id_,
                                                   .workspace_id_   = upload.workspace_id_,
                                                   .kind_           = upload.kind_,
                                                   .title_          = upload.media_type_,
                                                   .storage_uri_    = std::format("managed_file:{}", *upload.commit_object_key_),
                                                   .content_sha256_ = upload.declared_sha256_,
                                                   .byte_size_      = upload.declared_size_,
                                                   .media_type_     = upload.media_type_,
                                                   .chunk_size_     = upload.chunk_size_,
                                                   .created_at_     = now,
                                               },
                                               now);
    if (!published)
      return std::unexpected(store_error_precise(published.error()));
    ++summary.published_;
    return {};
  };

  if (upload.status_ == store::artifact_upload_status::committing) {
    // Without the durably recorded rename target there is no evidence to resolve
    // the crash window, and confine fails closed on a symlinked/replaced object.
    auto published = upload.commit_object_key_ ? confine(_published_root, *upload.commit_object_key_)
                                               : std::unexpected(error(error_code::failed_precondition, "no rename target"));
    auto staging   = confine(_staging_root, upload.temp_object_key_);
    if (!published || !staging)
      return fail_closed();
    // The rename already completed and the published object verifies.
    auto published_ok = object_matches(*published, upload.declared_size_, upload.declared_sha256_);
    if (!published_ok)
      return std::unexpected(std::move(published_ok.error()));
    if (*published_ok) {
      if (auto finished = finish_publication(); !finished)
        return std::unexpected(std::move(finished.error()));
      std::error_code ec;
      std::filesystem::remove(*staging, ec); // defensive: normally already renamed away
      return {};
    }
    // The rename had not yet occurred and the fully staged object still verifies:
    // complete the rename OUTSIDE the transaction, then publish (ADR-0032).
    auto staging_ok = object_matches(*staging, upload.declared_size_, upload.declared_sha256_);
    if (!staging_ok)
      return std::unexpected(std::move(staging_ok.error()));
    if (*staging_ok) {
      std::error_code ec;
      std::filesystem::rename(*staging, *published, ec);
      if (ec)
        return std::unexpected(error(error_code::internal, "could not complete the interrupted artifact rename"));
      return finish_publication();
    }
    // Neither object is present and verified: never guess past missing evidence.
    return fail_closed();
  }

  // A `staging` upload: reconcile the temp object against the durable offset.
  auto staging = confine(_staging_root, upload.temp_object_key_);
  if (!staging) // symlinked or replaced staging object
    return fail_closed();
  auto size = object_size(*staging);
  if (!size)
    return std::unexpected(std::move(size.error()));
  if (!size->has_value() || **size < upload.committed_offset_)
    // Missing object, or fewer durable bytes than the committed offset (short).
    return fail_closed();
  if (**size > upload.committed_offset_) {
    if (auto truncated = truncate_object(*staging, upload.committed_offset_); !truncated)
      return std::unexpected(std::move(truncated.error()));
    ++summary.truncated_;
    return {};
  }
  ++summary.consistent_;
  return {};
}

auto artifact_service::reconcile_pending_uploads() -> std::expected<artifact_reconciliation_summary, error> {
  auto pending = _artifacts->pending_uploads();
  if (!pending)
    return std::unexpected(store_error(pending.error()));

  artifact_reconciliation_summary summary;
  for (const auto& upload : *pending) {
    ++summary.scanned_;
    if (auto reconciled = reconcile_one_upload(upload, summary); !reconciled)
      return std::unexpected(std::move(reconciled.error()));
  }
  return summary;
}

auto artifact_service::sweep_expired_staging() -> std::expected<std::size_t, error> {
  auto pending = _artifacts->pending_uploads();
  if (!pending)
    return std::unexpected(store_error(pending.error()));
  const auto  now   = _clock();
  std::size_t swept = 0;
  for (const auto& upload : *pending) {
    // Never sweep a `committing` row, and never a row whose bounded TTL is unspent.
    if (upload.status_ != store::artifact_upload_status::staging || upload.expires_at_ > now)
      continue;
    // Win the conditional generation fence first. A concurrent commit that already
    // advanced this row to `committing` makes the fenced update a no-op (conflict),
    // which we skip so the sweep never races a live publication.
    auto expired = _artifacts->expire_staging(upload.id_, upload.generation_, now);
    if (!expired) {
      if (expired.error().code() == store::error_code::conflict)
        continue;
      return std::unexpected(store_error_precise(expired.error()));
    }
    // Only after winning the fence, remove this upload's owned temp object. Idempotent.
    if (auto path = confine(_staging_root, upload.temp_object_key_)) {
      std::error_code ec;
      std::filesystem::remove(*path, ec);
    }
    ++swept;
  }
  return swept;
}

auto artifact_service::download_artifact(const ::centurion::v1::DownloadArtifactRequest& request,
                                         const artifact_download_sink& sink, std::stop_token stop,
                                         std::string_view principal) const -> std::expected<void, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!sink)
    return std::unexpected(error(error_code::invalid_argument, "a download sink is required"));
  if (!is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.artifact_id()))
    return std::unexpected(error(error_code::invalid_argument, "console_session_id and artifact_id must be canonical UUIDv7"));
  auto artifact = _artifacts->linked_artifact(principal, request.console_session_id(), request.artifact_id());
  if (!artifact)
    return std::unexpected(store_error(artifact.error()));
  if (!*artifact)
    return std::unexpected(not_found());
  const auto& record = **artifact;
  if (request.offset() > record.byte_size_)
    return std::unexpected(error(error_code::invalid_argument, "download offset is beyond the artifact size"));
  if (request.offset() != record.byte_size_ && request.offset() % record.chunk_size_ != 0U)
    return std::unexpected(error(error_code::invalid_argument, "download offset is not chunk-aligned"));

  auto path = confine(_published_root, record.id_);
  if (!path)
    return std::unexpected(std::move(path.error()));
  // Open the published object once and seek/pread each bounded chunk at its exact
  // offset (ADR-0032), so resident memory stays bounded by the fixed chunk size
  // rather than the total artifact size even for an artifact near the size ceiling.
  const int fd = ::open(path->c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return std::unexpected(error(error_code::internal, "could not open the published artifact object for reading"));
  struct ::stat info{};
  if (::fstat(fd, &info) != 0) {
    ::close(fd);
    return std::unexpected(error(error_code::internal, "could not stat the published artifact object"));
  }
  // The on-disk object must be a regular file of exactly the recorded size; a short,
  // grown, or replaced object is a store inconsistency rather than a client error.
  if (!S_ISREG(info.st_mode) || static_cast<std::uint64_t>(info.st_size) != record.byte_size_) {
    ::close(fd);
    return std::unexpected(error(error_code::internal, "published artifact size is inconsistent"));
  }

  for (std::uint64_t pos = request.offset(); pos < record.byte_size_;) {
    if (stop.stop_requested()) {
      ::close(fd);
      return {};
    }
    const auto length = std::min<std::uint64_t>(record.chunk_size_, record.byte_size_ - pos);
    auto       bytes  = pread_exact(fd, pos, static_cast<std::size_t>(length));
    if (!bytes) {
      ::close(fd);
      return std::unexpected(std::move(bytes.error()));
    }
    ::centurion::v1::DownloadArtifactResponse frame;
    auto*                                     chunk = frame.mutable_chunk();
    chunk->set_artifact_id(record.id_);
    chunk->set_offset(pos);
    chunk->set_data(std::move(*bytes));
    if (!sink(frame)) {
      ::close(fd);
      return std::unexpected(error(error_code::resource_exhausted, "artifact download consumer refused a chunk"));
    }
    pos += length;
  }
  ::close(fd);
  if (stop.stop_requested())
    return {};
  ::centurion::v1::DownloadArtifactResponse terminal;
  auto*                                     complete = terminal.mutable_complete();
  complete->set_artifact_id(record.id_);
  complete->set_total_size_bytes(record.byte_size_);
  complete->mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  complete->mutable_digest()->set_value(hex_decode(record.content_sha256_));
  if (!sink(terminal))
    return std::unexpected(error(error_code::resource_exhausted, "artifact download consumer refused completion"));
  return {};
}

auto reconcile_staged_artifacts(store::database& database, const std::filesystem::path& staging_root,
                                const std::filesystem::path& published_root, std::size_t artifact_chunk_bytes,
                                std::uint64_t artifact_total_bytes)
    -> std::expected<artifact_reconciliation_summary, std::string> {
  store::artifact_repository artifacts(database);
  store::console_repository  consoles(database);
  artifact_service reconciler(artifacts, consoles, staging_root, published_root, artifact_chunk_bytes, artifact_total_bytes);
  auto             reconciled = reconciler.reconcile_pending_uploads();
  if (!reconciled)
    return std::unexpected(std::string(reconciled.error().message()));
  return *reconciled;
}

} // namespace centurion::service
