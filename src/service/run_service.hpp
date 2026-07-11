#pragma once

#include <centurion/v1/common.pb.h>
#include <centurion/v1/run.pb.h>
#include <chrono>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace centurion::store {
class workflow_repository;
}

namespace centurion::service {

/** @brief Canonical Protobuf error detail returned at service boundaries. */
using error_detail = ::centurion::v1::ErrorDetail;

/** @brief Protobuf request for idempotently starting a workflow run. */
using start_run_request = ::centurion::v1::StartRunRequest;

/** @brief Protobuf response containing a started workflow run. */
using start_run_response = ::centurion::v1::StartRunResponse;

/** @brief Protobuf request selecting one workflow run. */
using get_run_request = ::centurion::v1::GetRunRequest;

/** @brief Protobuf response containing one workflow run. */
using get_run_response = ::centurion::v1::GetRunResponse;

/** @brief Protobuf request selecting committed run events after a cursor. */
using watch_run_request = ::centurion::v1::WatchRunRequest;

/** @brief Protobuf response containing one committed run event. */
using watch_run_response = ::centurion::v1::WatchRunResponse;

/** @brief Stable transport-independent application-service error classification. */
enum class error_code {
  invalid_argument,    /**< Request fields or payloads are invalid. */
  not_found,           /**< A requested durable entity does not exist. */
  already_exists,      /**< A requested durable identity already exists. */
  conflict,            /**< Idempotency or optimistic expectations conflict. */
  failed_precondition, /**< The operation is not available in the current state. */
  internal,            /**< Durable data or an internal dependency failed. */
};

/** @brief Classified failure produced by the Protobuf application service. */
class error {
  error_code  _code;
  std::string _message;

public:
  /**
   * @brief Construct a classified service failure.
   * @param code Stable application-service classification.
   * @param message Human-readable diagnostic without secrets.
   */
  error(error_code code, std::string message);

  /**
   * @brief Return the stable service classification.
   * @return Error code owned by this failure.
   */
  [[nodiscard]] auto code() const noexcept -> error_code;

  /**
   * @brief Return the human-readable service diagnostic.
   * @return Message owned by this failure.
   */
  [[nodiscard]] auto message() const noexcept -> std::string_view;

  /**
   * @brief Convert this failure to the canonical Protobuf error detail.
   * @return Versioned transport-independent error message.
   */
  [[nodiscard]] auto detail() const -> error_detail;
};

/** @brief Millisecond-resolution UTC timestamp produced by the service clock. */
using timestamp = std::chrono::sys_time<std::chrono::milliseconds>;

/** @brief Source of millisecond UTC timestamps used for durable service writes. */
using clock_source = std::function<timestamp()>;

/** @brief Embedded Protobuf adapter for durable workflow-run operations. */
class run_service {
  store::workflow_repository* _repository;
  clock_source                _clock;

public:
  /**
   * @brief Attach the service to a repository and optional clock.
   * @param repository Durable repository that must outlive this service.
   * @param clock Timestamp source; an empty source uses the system clock.
   */
  explicit run_service(store::workflow_repository& repository, clock_source clock = {});

  /**
   * @brief Idempotently create or recover a pending workflow run.
   * @param request Versioned Protobuf start request with a UUIDv7 request ID.
   * @return Started run response or a classified service failure.
   */
  auto start_run(const start_run_request& request) -> std::expected<start_run_response, error>;

  /**
   * @brief Retrieve the current durable projection of one workflow run.
   * @param request Versioned Protobuf run lookup request.
   * @return Run response or a classified service failure.
   */
  [[nodiscard]] auto get_run(const get_run_request& request) const -> std::expected<get_run_response, error>;

  /**
   * @brief Replay committed events after an exclusive durable cursor.
   * @param request Versioned replay request; live following is not yet supported.
   * @return Ordered replay responses or a classified service failure.
   */
  [[nodiscard]] auto watch_run(const watch_run_request& request) const -> std::expected<std::vector<watch_run_response>, error>;
};

} // namespace centurion::service
