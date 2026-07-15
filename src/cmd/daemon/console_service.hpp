#pragma once

#include "console_engine.hpp"
#include "run_service.hpp"

#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <expected>
#include <functional>
#include <stop_token>
#include <string_view>

namespace centurion::service {

/** @brief Generated-message adapter over Protobuf-free daemon console operations. */
class console_service {
  console_engine* _engine;

public:
  /** @brief Non-blocking adapter sink for one committed console response. */
  using watch_sink = std::function<bool(const ::centurion::v1::WatchConsoleResponse&)>;

  explicit console_service(console_engine& engine) noexcept;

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
  /** @brief Return authoritative renderer-neutral command help and completion metadata. */
  [[nodiscard]] auto command_catalog(const ::centurion::v1::GetConsoleCommandCatalogRequest& request) const
      -> std::expected<::centurion::v1::GetConsoleCommandCatalogResponse, error>;
  [[nodiscard]] auto watch(const ::centurion::v1::WatchConsoleRequest& request, std::string_view principal,
                           const watch_sink& sink, std::stop_token stop = {}) const -> std::expected<void, error>;

  /** @brief Populate readiness and currently implemented console capability versions. */
  [[nodiscard]] auto health() const -> ::centurion::v1::CheckResponse;
};

} // namespace centurion::service
