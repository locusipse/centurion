/**
 * @file
 * @brief Declares the daemon's canonical ArtifactService application adapter.
 *
 * Generated artifact requests enter this private contract before transport-specific framing; run authorization,
 * durable repositories, staging roots, and download sinks are explicit dependencies.
 * @see artifact_service.cpp
 * @see rpc_dispatch.hpp
 */
#pragma once

#include "artifact_reconcile.hpp"
#include "run_service.hpp"

#include <centurion/v1/artifact.pb.h>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string_view>

namespace centurion::store {
class artifact_repository;
class console_repository;
struct artifact_upload;
} // namespace centurion::store

namespace centurion::service {

/** @brief Bounded sink invoked once per streamed download frame; returns false to stop production. */
using artifact_download_sink = std::function<bool(const ::centurion::v1::DownloadArtifactResponse&)>;

/**
 * @brief Daemon application service for authorized artifact metadata, confined
 *        staging upload, verified atomic publication, and bounded download (ADR-0032).
 *
 * Authorization for every operation proves owned-console and linked-run lineage
 * exactly as `RunService::WatchRun`/`PrepareRunFollow` do (task 5301): a missing,
 * foreign, or unauthorized identifier resolves to the same non-leaking not-found
 * projection. Large or binary bodies stay on disk in a confined, daemon-owned
 * staging object; only offset-addressed metadata and content cross the boundary.
 *
 * Startup reconciliation of the rename/transaction crash window and generation-fenced
 * TTL expiry are provided by `reconcile_pending_uploads` and `sweep_expired_staging`.
 * Committed-offset resume across a daemon restart is realized by `upload_artifact`
 * accepting a reconnecting client exactly at the durable committed offset. A
 * published immutable artifact stays governed by committed retention and audit-hold
 * policy; neither reconciliation nor expiry ever deletes it.
 */
class artifact_service {
  store::artifact_repository* _artifacts;
  store::console_repository*  _consoles;
  std::filesystem::path       _staging_root;
  std::filesystem::path       _published_root;
  std::size_t                 _artifact_chunk_bytes;
  std::uint64_t               _artifact_total_bytes;
  clock_source                _clock;

  /**
   * @brief Reconcile one non-terminal upload against its confined filesystem evidence.
   *
   * The single-upload core shared by startup `reconcile_pending_uploads` and the
   * in-session `committing` recovery inside `commit_artifact_upload`, so both drive
   * byte-identical fail-closed rules (ADR-0032) rather than forking a second
   * reconciliation implementation. Advances the matching counter in @p summary.
   */
  auto reconcile_one_upload(const store::artifact_upload& upload, artifact_reconciliation_summary& summary)
      -> std::expected<void, error>;

public:
  /**
   * @brief Attach the service to its durable repositories and confined storage roots.
   * @param artifacts Durable artifact-transfer repository that must outlive this service.
   * @param consoles Console-lineage authorization repository that must outlive this service.
   * @param staging_root Daemon-owned confined directory holding in-progress upload objects.
   * @param published_root Daemon-owned confined directory holding published artifact objects.
   * @param artifact_chunk_bytes Frozen service-plane ceiling for each transfer chunk.
   * @param artifact_total_bytes Frozen service-plane ceiling for each artifact object.
   * @param clock Timestamp source; an empty source uses the system clock.
   */
  explicit artifact_service(store::artifact_repository& artifacts, store::console_repository& consoles,
                            std::filesystem::path staging_root, std::filesystem::path published_root,
                            std::size_t artifact_chunk_bytes, std::uint64_t artifact_total_bytes, clock_source clock = {});

  /** @brief Read one authorized artifact's bounded metadata. */
  [[nodiscard]] auto get_artifact(const ::centurion::v1::GetArtifactRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::GetArtifactResponse, error>;

  /** @brief List one stable authorized page of artifact metadata. */
  [[nodiscard]] auto list_artifacts(const ::centurion::v1::ListArtifactsRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::ListArtifactsResponse, error>;

  /** @brief Idempotently admit one immutable upload declaration into a confined temp object. */
  auto begin_artifact_upload(const ::centurion::v1::BeginArtifactUploadRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::BeginArtifactUploadResponse, error>;

  /** @brief Accept one generation-fenced exact-offset ordered chunk into the temp object. */
  auto upload_artifact(const ::centurion::v1::UploadArtifactRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::UploadArtifactResponse, error>;

  /** @brief Report the last committed durable offset for an authorized upload. */
  [[nodiscard]] auto get_artifact_upload(const ::centurion::v1::GetArtifactUploadRequest& request,
                                         std::string_view                                 principal) const
      -> std::expected<::centurion::v1::GetArtifactUploadResponse, error>;

  /** @brief Reauthorize, reverify digest/size/generation, and atomically publish one upload. */
  auto commit_artifact_upload(const ::centurion::v1::CommitArtifactUploadRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::CommitArtifactUploadResponse, error>;

  /** @brief Win a generation fence and idempotently remove the upload's confined temp object. */
  auto abort_artifact_upload(const ::centurion::v1::AbortArtifactUploadRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::AbortArtifactUploadResponse, error>;

  /**
   * @brief Reconcile every non-terminal upload against its confined filesystem evidence at startup (ADR-0032).
   *
   * For a `staging` upload this compares the durable committed offset with the temp
   * object: it truncates uncommitted trailing bytes when the object is longer, leaves
   * a matching object untouched for resume, and fails the upload closed on a missing,
   * short, symlinked, or replaced object. For a `committing` upload it finishes the
   * interrupted publication when the recorded rename target already verifies, completes
   * a rename that had not yet occurred from a still-verifying staged object, and fails
   * closed when neither object is present and verified. It never guesses past missing
   * evidence and never touches a published or committed artifact. Idempotent: a second
   * pass over reconciled state is a no-op.
   * @return Aggregate reconciliation counts, or a classified error.
   */
  auto reconcile_pending_uploads() -> std::expected<artifact_reconciliation_summary, error>;

  /**
   * @brief Sweep expired `staging` uploads: win a generation fence, then remove the owned temp object.
   *
   * Only a still-`staging` upload whose bounded TTL has elapsed is swept, and only
   * after the conditional generation fence is won, so the sweep can never race a
   * concurrent commit or delete a published artifact. Removal of the confined temp
   * object is idempotent.
   * @return Number of uploads expired and cleaned up, or a classified error.
   */
  auto sweep_expired_staging() -> std::expected<std::size_t, error>;

  /**
   * @brief Server-stream bounded exact-offset content from an authorized aligned offset to terminal evidence.
   * @param request Console, artifact, and aligned start offset.
   * @param sink Required bounded callback invoked once per frame in offset order; refusal is resumable resource exhaustion.
   * @param stop Cancellation token; a caller stop resolves to a clean success.
   * @param principal Authenticated caller principal.
   * @return Success after accepted terminal completion or cancellation, or a classified failure.
   */
  [[nodiscard]] auto download_artifact(const ::centurion::v1::DownloadArtifactRequest& request,
                                       const artifact_download_sink& sink, std::stop_token stop, std::string_view principal) const
      -> std::expected<void, error>;
};

} // namespace centurion::service
