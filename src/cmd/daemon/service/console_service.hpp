/**
 * @file
 * @brief Declares the transport-neutral Protobuf console service adapter.
 *
 * Loopback and service-plane listeners invoke this private contract to expose console, health, and model operations
 * backed by one shared console engine and RPC semantics table.
 * @see console_engine.hpp
 * @see rpc_semantics.hpp
 */
#pragma once

#include "console_engine.hpp"
#include "rpc_semantics.hpp"
#include "run_service.hpp"

#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <stop_token>
#include <string_view>

namespace centurion::service {

/** @brief Generated-message adapter over Protobuf-free daemon console operations. */
class console_service {
  console_engine*      _engine;
  rpc_capability_probe _capability_extension;

public:
  /** @brief Non-blocking adapter sink for one committed console response. */
  using watch_sink = std::function<bool(const ::centurion::v1::WatchConsoleResponse&)>;
  /** @brief Non-blocking adapter sink for one committed model-catalog revision. */
  using model_watch_sink = std::function<bool(const ::centurion::v1::WatchModelsResponse&)>;

  explicit console_service(console_engine& engine) noexcept;

  /**
   * @brief Construct with an additional capability probe consulted for keys the console does not own.
   * @param engine Console engine backing the console/chat surfaces.
   * @param capability_extension Fail-closed probe consulted for non-console capability keys (the
   *        workspace and artifact-transfer capabilities); an empty probe advertises nothing extra.
   * @note A composition root that serves the workspace surface must supply a probe
   *       chain including `workspace_capability_probe`. Without it the workspace
   *       keys resolve to `nullopt` and the daemon advertises no workspace
   *       capability — which is the fail-closed outcome, not a fallback.
   * @note The extension is consulted only after the console's own keys, so it never
   *       overrides a console capability and its `nullopt` for a key it does not own
   *       simply lets the daemon-wide gate fail that key closed.
   */
  explicit console_service(console_engine& engine, rpc_capability_probe capability_extension) noexcept;

  auto create(const ::centurion::v1::CreateConsoleSessionRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::CreateConsoleSessionResponse, error>;
  [[nodiscard]] auto get(const ::centurion::v1::GetConsoleSessionRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::GetConsoleSessionResponse, error>;
  [[nodiscard]] auto list(const ::centurion::v1::ListConsoleSessionsRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::ListConsoleSessionsResponse, error>;
  auto close(const ::centurion::v1::CloseConsoleSessionRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::CloseConsoleSessionResponse, error>;
  auto submit(const ::centurion::v1::SubmitConsoleInputRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::SubmitConsoleInputResponse, error>;
  /** @brief Invoke or replay one authenticated daemon-owned model refresh. */
  auto refresh_models(const ::centurion::v1::RefreshModelsRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::RefreshModelsResponse, error>;
  [[nodiscard]] auto list_models(const ::centurion::v1::ListModelsRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::ListModelsResponse, error>;
  [[nodiscard]] auto explain_model(const ::centurion::v1::ExplainModelRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::ExplainModelResponse, error>;
  [[nodiscard]] auto current_model_selection(const ::centurion::v1::GetConsoleModelSelectionRequest& request,
                                             std::string_view                                        principal) const
      -> std::expected<::centurion::v1::GetConsoleModelSelectionResponse, error>;
  auto select_model(const ::centurion::v1::SelectConsoleModelRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::SelectConsoleModelResponse, error>;
  /** @brief Replay and optionally follow bounded durable model-catalog revisions. */
  [[nodiscard]] auto watch_models(const ::centurion::v1::WatchModelsRequest& request, std::string_view principal,
                                  const model_watch_sink& sink, std::stop_token stop = {}) const -> std::expected<void, error>;
  /** @brief Return authoritative renderer-neutral command help and completion metadata. */
  [[nodiscard]] auto command_catalog(const ::centurion::v1::GetConsoleCommandCatalogRequest& request) const
      -> std::expected<::centurion::v1::GetConsoleCommandCatalogResponse, error>;
  [[nodiscard]] auto watch(const ::centurion::v1::WatchConsoleRequest& request, std::string_view principal,
                           const watch_sink& sink, std::stop_token stop = {}) const -> std::expected<void, error>;

  /** @brief Populate readiness and currently implemented console capability versions. */
  [[nodiscard]] auto health() const -> ::centurion::v1::CheckResponse;

  /**
   * @brief Resolve one capability key against the advertised health surface.
   * @param capability Canonical capability key as advertised by `health()`.
   * @return The advertised version, or `nullopt` when this daemon advertises no such key.
   * @note This backs the dispatch-boundary gate in `authorize_rpc_capability`. It
   *       evaluates only the evidence one key needs, so gating a call never pays for
   *       the full `health()` projection. A version of zero means advertised but
   *       degraded and is not, by itself, a dispatch rejection.
   */
  [[nodiscard]] auto advertised_capability(std::string_view capability) const -> std::optional<std::uint32_t>;
};

} // namespace centurion::service
