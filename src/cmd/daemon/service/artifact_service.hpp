#pragma once

#include "run_service.hpp"

#include <centurion/v1/artifact.pb.h>
#include <expected>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string_view>

namespace centurion::store {
class artifact_repository;
class console_repository;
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
 * Startup reconciliation of the rename/transaction crash window, committed-offset
 * resume across a daemon restart, generation-fenced TTL expiry, and retention /
 * audit-hold policy are deliberately out of scope and owned by task 5286. This
 * service leaves a durable `committing` seam that task 5286's reconciler resolves.
 */
class artifact_service {
  store::artifact_repository* _artifacts;
  store::console_repository*  _consoles;
  std::filesystem::path       _staging_root;
  std::filesystem::path       _published_root;
  clock_source                _clock;

public:
  /**
   * @brief Attach the service to its durable repositories and confined storage roots.
   * @param artifacts Durable artifact-transfer repository that must outlive this service.
   * @param consoles Console-lineage authorization repository that must outlive this service.
   * @param staging_root Daemon-owned confined directory holding in-progress upload objects.
   * @param published_root Daemon-owned confined directory holding published artifact objects.
   * @param clock Timestamp source; an empty source uses the system clock.
   */
  explicit artifact_service(store::artifact_repository& artifacts, store::console_repository& consoles,
                            std::filesystem::path staging_root, std::filesystem::path published_root, clock_source clock = {});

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
                                         std::string_view principal) const
      -> std::expected<::centurion::v1::GetArtifactUploadResponse, error>;

  /** @brief Reauthorize, reverify digest/size/generation, and atomically publish one upload. */
  auto commit_artifact_upload(const ::centurion::v1::CommitArtifactUploadRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::CommitArtifactUploadResponse, error>;

  /** @brief Win a generation fence and idempotently remove the upload's confined temp object. */
  auto abort_artifact_upload(const ::centurion::v1::AbortArtifactUploadRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::AbortArtifactUploadResponse, error>;

  /**
   * @brief Server-stream bounded exact-offset content from an authorized aligned offset to terminal evidence.
   * @param request Console, artifact, and aligned start offset.
   * @param sink Required bounded callback invoked once per frame in offset order.
   * @param stop Cancellation token; a caller stop resolves to a clean success.
   * @param principal Authenticated caller principal.
   * @return Success after terminal completion or cancellation, or a classified failure.
   */
  [[nodiscard]] auto download_artifact(const ::centurion::v1::DownloadArtifactRequest& request,
                                       const artifact_download_sink& sink, std::stop_token stop,
                                       std::string_view principal) const -> std::expected<void, error>;
};

} // namespace centurion::service
