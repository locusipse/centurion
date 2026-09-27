/**
 * @file
 * @brief Declares the canonical run application service and error vocabulary.
 *
 * All transport and console bridges share this private Protobuf-facing contract for run ownership, lifecycle control,
 * replayable watching, and stable status translation.
 * @see run_service.cpp
 * @see rpc_semantics.hpp
 */
#pragma once

#include "admission.hpp"

#include <centurion/v1/common.pb.h>
#include <centurion/v1/run.pb.h>
#include <chrono>
#include <concepts>
#include <expected>
#include <functional>
#include <google/protobuf/any.pb.h>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace centurion::store {
class bundle_repository;
class console_repository;
class run_control_repository;
class workflow_repository;
} // namespace centurion::store

namespace centurion::notify {
class run_notifier;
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

/** @brief Protobuf request authorizing a console-linked follow cursor. */
using prepare_run_follow_request = ::centurion::v1::PrepareRunFollowRequest;

/** @brief Protobuf response containing an authorized follow directive. */
using prepare_run_follow_response = ::centurion::v1::PrepareRunFollowResponse;

using pause_run_request   = ::centurion::v1::PauseRunRequest;
using pause_run_response  = ::centurion::v1::PauseRunResponse;
using resume_run_request  = ::centurion::v1::ResumeRunRequest;
using resume_run_response = ::centurion::v1::ResumeRunResponse;
using cancel_run_request  = ::centurion::v1::CancelRunRequest;
using cancel_run_response = ::centurion::v1::CancelRunResponse;

/** @brief Protobuf request for starting one host-installed bundle without a console session. */
using start_bundle_run_request = ::centurion::v1::StartBundleRunRequest;

/** @brief Protobuf response containing the admitted run and the bundle that admitted it. */
using start_bundle_run_response = ::centurion::v1::StartBundleRunResponse;

/** @brief Protobuf request selecting the bundles one principal may start. */
using list_workflow_bundles_request = ::centurion::v1::ListWorkflowBundlesRequest;

/** @brief Protobuf response containing one authorized bundle page. */
using list_workflow_bundles_response = ::centurion::v1::ListWorkflowBundlesResponse;

/** @brief Protobuf request selecting one page of a run's supervised launches (decision 1157). */
using list_run_executions_request = ::centurion::v1::ListRunExecutionsRequest;

/** @brief Protobuf response containing one oldest-first page of a run's launches. */
using list_run_executions_response = ::centurion::v1::ListRunExecutionsResponse;

/** @brief Durable control action supplied to the non-blocking runtime hint. */
enum class run_control_action { pause, resume, cancel };

/** @brief Non-blocking post-commit hint used to stop live work and wake supervisors. */
using run_control_signal = std::function<void(std::string_view run_id, run_control_action action)>;

/** @brief Millisecond-resolution UTC timestamp produced by the service clock. */
using timestamp = std::chrono::sys_time<std::chrono::milliseconds>;

/** @brief Source of millisecond UTC timestamps used for durable service writes. */
using clock_source = std::function<timestamp()>;

/** @brief Stable transport-independent application-service error classification. */
enum class error_code {
  unauthenticated,     /**< The request has no valid authenticated principal. */
  permission_denied,   /**< The authenticated principal lacks an operation scope. */
  invalid_argument,    /**< Request fields or payloads are invalid. */
  not_found,           /**< A requested durable entity does not exist. */
  already_exists,      /**< A requested durable identity already exists. */
  conflict,            /**< Idempotency or optimistic expectations conflict. */
  aborted,             /**< A retryable concurrency transaction was aborted. */
  failed_precondition, /**< The operation is not available in the current state. */
  resource_exhausted,  /**< A configured request or response bound was exceeded. */
  unavailable,         /**< A required daemon service is not ready. */
  deadline_exceeded,   /**< The operation did not complete before its deadline. */
  cancelled,           /**< The operation was cancelled before completion. */
  internal,            /**< Durable data or an internal dependency failed. */
};

/** @brief Public bounds enforced by the canonical service-error encoder. */
struct error_limits {
  static constexpr std::size_t maximum_message_bytes        = 1024U; /**< Maximum UTF-8 diagnostic size. */
  static constexpr std::size_t maximum_metadata_entries     = 8U;    /**< Maximum allowlisted metadata entries. */
  static constexpr std::size_t maximum_metadata_value_bytes = 256U;  /**< Maximum UTF-8 metadata value size. */
  static constexpr std::size_t maximum_typed_details        = 4U;    /**< Maximum typed safe detail count. */
  static constexpr std::size_t maximum_typed_detail_bytes   = 4096U; /**< Maximum encoded size of one detail. */
  static constexpr std::size_t maximum_typed_details_bytes  = 8192U; /**< Maximum encoded size of all details. */
};

/** @brief Optional bounded facts attached to one canonical service failure. */
struct error_options {
  bool                                             retryable_{};   /**< Whether retrying may succeed without changing input. */
  std::optional<timestamp>                         retry_after_{}; /**< Earliest useful retry time, when known. */
  std::vector<std::pair<std::string, std::string>> metadata_{};    /**< Safe key/value facts from the canonical allowlist. */
  std::vector<::google::protobuf::Any>             details_{};     /**< Allowlisted typed safe facts. */
};

/** @brief Classified failure produced by the Protobuf application service. */
class error {
  error_code                                       _code;
  std::string                                      _message;
  bool                                             _retryable{};
  std::optional<timestamp>                         _retry_after;
  std::vector<std::pair<std::string, std::string>> _metadata;
  std::vector<::google::protobuf::Any>             _typed_details;

public:
  /**
   * @brief Construct a classified service failure.
   * @param code Stable application-service classification.
   * @param message Human-readable diagnostic without secrets.
   */
  error(error_code code, std::string message);

  /**
   * @brief Construct a classified failure with one bounded typed detail.
   * @param code Stable application-service classification.
   * @param message Human-readable diagnostic without secrets.
   * @param typed_detail One allowlisted safe detail.
   */
  error(error_code code, std::string message, ::google::protobuf::Any typed_detail);

  /**
   * @brief Construct a classified failure with bounded canonical options.
   * @param code Stable application-service classification.
   * @param message Human-readable diagnostic without secrets.
   * @param options Retry and safe-detail facts; invalid options fail closed to an internal error.
   * @note Metadata keys are limited to correlation_id, limit, operation, request_id,
   * resource_type, retry_scope, stream, and trace_id.
   */
  error(error_code code, std::string message, error_options options);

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

/** @brief Bounded sink callback for incremental event delivery in follow_run. */
class event_sink {
  std::function<bool(const watch_run_response&)> _sink;

public:
  /** @brief Construct an empty sink. */
  event_sink() = default;

  /**
   * @brief Adapt a delivery callback; boolean callbacks may reject and legacy void callbacks always accept.
   * @tparam Sink Callback type invocable with one watch response.
   * @param sink Callback to own.
   */
  template <typename Sink>
    requires(!std::same_as<std::remove_cvref_t<Sink>, event_sink> && std::invocable<Sink&, const watch_run_response&>)
  event_sink(Sink sink) {
    _sink = [sink = std::move(sink)](const watch_run_response& response) mutable {
      if constexpr (std::same_as<std::invoke_result_t<Sink&, const watch_run_response&>, bool>) {
        return std::invoke(sink, response);
      } else {
        std::invoke(sink, response);
        return true;
      }
    };
  }

  /** @brief Report whether a callback is present. @return True when delivery can be attempted. */
  explicit operator bool() const noexcept {
    return static_cast<bool>(_sink);
  }

  /** @brief Deliver one response. @param response Committed event or non-advancing keepalive. @return True only when accepted. */
  auto operator()(const watch_run_response& response) const -> bool {
    return _sink(response);
  }
};

/**
 * @brief Derive the non-secret opaque ledger principal for an authenticated loopback token.
 * @param validated_token Bearer token already validated by the transport adapter.
 * @return Stable principal containing no recoverable credential material.
 */
[[nodiscard]] auto loopback_token_principal(std::string_view validated_token) -> std::string;

/** @brief Canonical capability key gating the non-console host-installed bundle surface. */
inline constexpr std::string_view workflow_bundle_capability = "centurion.workflow.bundles";

/**
 * @brief Validate one host-installed bundle input contract's declared shape.
 * @param contract_json Canonical bundle input contract as JSON.
 * @return `nullopt` when the contract is usable, otherwise a redacted reason it is not.
 *
 * The contract is a bounded declaration — `schema_version`, a `required` object
 * of field names to JSON type names, and a boolean `additional_properties` — and
 * deliberately not a general schema language. A host validates a contract with
 * this before installing it; admission re-checks it and reports a malformed
 * contract as an internal defect rather than admitting an unchecked input.
 */
[[nodiscard]] auto validate_bundle_input_contract(std::string_view contract_json) -> std::optional<std::string>;

/** @brief Return the lowercase SHA-256 digest of canonical semantic request bytes. */
[[nodiscard]] auto semantic_sha256(std::string_view canonical_bytes) -> std::string;

/** @brief Daemon application service for durable workflow-run operations. */
class run_service {
  store::workflow_repository*    _repository;
  store::console_repository*     _console_repository;
  store::run_control_repository* _control_repository;
  store::bundle_repository*      _bundle_repository{};
  clock_source                   _clock;
  notify::run_notifier*          _notifier;
  std::chrono::milliseconds      _poll_interval;
  run_control_signal             _control_signal;
  std::string                    _policy_snapshot;
  std::string                    _budget_snapshot;
  admission_probe                _admission;

  /**
   * @brief Authorize one run-scoped watch/follow call against console lineage.
   *
   * `WatchRun` names its console optionally. When the field is present the
   * check is the same selected-console lineage proof `PrepareRunFollow`
   * performs. When it is absent the run itself is the authorization target:
   * a run claimed by any console the principal does not own projects as
   * absent, and only a run no console claims stays on the ungated baseline
   * run surface. Omitting the identifier therefore cannot widen reach, which
   * is the ADR-0032 rule that an identifier is never bearer authority.
   *
   * @param request Watch request carrying the run and optional console.
   * @param principal Authenticated caller principal.
   * @return Empty on success, or the same non-leaking not-found projection an
   *         absent run produces.
   */
  [[nodiscard]] auto authorize_run_watch(const watch_run_request& request, std::string_view principal) const
      -> std::expected<void, error>;

  /**
   * @brief Enforce the console-lineage rule for a run named by identifier alone.
   *
   * The single source of truth for the run-as-authorization-target check shared
   * by WatchRun (when it omits its console) and GetRun. A run claimed by any
   * console the principal does not own projects as the same non-leaking
   * not-found an absent run produces; a run no console claims stays on the
   * ungated baseline run surface, as do embedded and test compositions that
   * attach no console repository. This is the ADR-0032 rule that an identifier
   * is never bearer authority (decision 820).
   *
   * A run admitted through a host-installed bundle is authorized the same way:
   * it belongs to the principal recorded on its admission, and it projects as the
   * same non-leaking not-found to every other principal, so a bundle start does
   * not land on the ungated baseline surface merely because it has no console.
   *
   * @param run_id Durable run identifier.
   * @param principal Authenticated caller principal.
   * @return Empty on success, or the non-leaking not-found projection.
   */
  [[nodiscard]] auto authorize_run_lineage(std::string_view run_id, std::string_view principal) const
      -> std::expected<void, error>;

  /**
   * @brief Follow a run through the bounded replay-to-live adapter (notifier path).
   *
   * Selected by follow_run when a notifier is attached (decision 794). Subscribes
   * for per-run commit hints before the initial durable read, replays committed
   * events after `after_sequence`, and follows coalesced hints until a terminal
   * event is delivered, the run is already terminal through the resume cursor, or
   * the caller cancels. The durable-cursor and old-client semantics are identical
   * to the poll fallback in follow_run; only the streaming mechanism differs.
   *
   * Callers reach this only after follow_run has validated the request, enforced
   * the console-lineage authorization guard, and confirmed the run exists.
   *
   * @param request Versioned Protobuf request; run_id and after_sequence are used.
   * @param sink    Required callback invoked once per event in sequence order.
   * @param stop    Cancellation token; a caller stop resolves to a clean success.
   * @return Success after terminal delivery or cancellation, or a classified failure.
   */
  [[nodiscard]] auto follow_run_streamed(const watch_run_request& request, const event_sink& sink, std::stop_token stop) const
      -> std::expected<void, error>;

public:
  /** @brief Stable principal used by the trusted in-process embedded adapter. */
  static constexpr std::string_view embedded_principal = "centurion:embedded:local";
  /**
   * @brief Attach the service to a repository and optional follow configuration.
   * @param repository    Durable repository that must outlive this service.
   * @param clock         Timestamp source; an empty source uses the system clock.
   * @param notifier      Optional in-process notifier for hint-driven following;
   *                      nullptr selects poll-fallback mode for follow_run.
   * @param poll_interval Interval between replay attempts when no notifier is
   *                      attached; default 250 ms and required to be positive
   *                      when follow_run uses polling. Has no effect when a
   *                      notifier is supplied.
   * @param console_repository Optional selected-console authorization repository.
   * @param control_repository Optional durable run-control repository.
   * @param control_signal Optional post-commit live-work coordination hint.
   * @param policy_snapshot Frozen effective policy admitted with a new run.
   * @param budget_snapshot Frozen effective budgets admitted with a new run.
   * @param bundle_repository Optional host-installed bundle repository. Without
   *                          it the bundle surface is unavailable and a
   *                          bundle-admitted run stays on the ungated baseline
   *                          run surface, exactly as a composition without a
   *                          console repository does for console lineage.
   */
  explicit run_service(store::workflow_repository& repository, clock_source clock = {}, notify::run_notifier* notifier = nullptr,
                       std::chrono::milliseconds      poll_interval      = std::chrono::milliseconds{250},
                       store::console_repository*     console_repository = nullptr,
                       store::run_control_repository* control_repository = nullptr, run_control_signal control_signal = {},
                       std::string policy_snapshot = {}, std::string budget_snapshot = {},
                       store::bundle_repository* bundle_repository = nullptr, admission_probe admission = {});

  /**
   * @brief Idempotently admit or replay one non-console start of a host-installed bundle.
   * @param request Versioned Protobuf request naming a bundle and carrying a UUIDv7 request ID.
   * @param principal Stable authenticated identity that scopes the request ID and is authorized against the bundle.
   * @return The admitted run with its frozen bundle, or a classified service failure.
   *
   * The call creates no console session and can never produce a console-linked
   * run: the schema refuses a console link on a bundle-admitted run in both
   * directions. Every deterministic refusal of a well-formed identified request
   * — an unknown bundle, a retired one, an unauthorized principal, an input the bundle does not
   * accept, or an input carrying a reserved key — is committed to the request
   * ledger, so a retry of the same identity replays it and a changed input under
   * that identity conflicts.
   */
  auto start_bundle_run(const start_bundle_run_request& request, std::string_view principal = embedded_principal)
      -> std::expected<start_bundle_run_response, error>;

  /**
   * @brief List the host-installed bundles one authenticated principal may start.
   * @param request Versioned Protobuf request carrying an optional bounded page.
   * @param principal Authenticated caller principal.
   * @return The authorized page, or a classified service failure. A retired
   *         version is absent from the page: the catalog is what the host still
   *         offers, and an uninstalled workflow lists nothing while every run it
   *         admitted stays readable. A bundle the
   *         principal cannot start is absent rather than reported as forbidden.
   */
  [[nodiscard]] auto list_bundles(const list_workflow_bundles_request& request,
                                  std::string_view                     principal = embedded_principal) const
      -> std::expected<list_workflow_bundles_response, error>;

  /** @brief Admit or replay durable pause intent through selected-console lineage. */
  auto pause_run(const pause_run_request& request, std::string_view principal) -> std::expected<pause_run_response, error>;

  /** @brief Release a safely paused lineage through selected-console authorization. */
  auto resume_run(const resume_run_request& request, std::string_view principal) -> std::expected<resume_run_response, error>;

  /** @brief Atomically cancel a run subtree through selected-console lineage. */
  auto cancel_run(const cancel_run_request& request, std::string_view principal) -> std::expected<cancel_run_response, error>;

  /**
   * @brief Authorize and validate a durable follow cursor through selected-console lineage.
   * @param request Console, run, and exclusive event cursor.
   * @param principal Authenticated caller principal.
   * @return Authorized bounded directive or a classified failure.
   */
  [[nodiscard]] auto prepare_run_follow(const prepare_run_follow_request& request, std::string_view principal) const
      -> std::expected<prepare_run_follow_response, error>;

  /**
   * @brief Idempotently create or recover a pending workflow run.
   * @param request Versioned Protobuf start request with a UUIDv7 request ID.
   * @param principal Stable authenticated identity that scopes the request ID.
   * @return Started run response or a classified service failure.
   */
  auto start_run(const start_run_request& request, std::string_view principal = embedded_principal)
      -> std::expected<start_run_response, error>;

  /**
   * @brief Retrieve the current durable projection of one workflow run.
   * @param request Versioned Protobuf run lookup request.
   * @param principal Authenticated caller principal used for selected-console authorization.
   * @return Run response or a classified service failure.
   */
  [[nodiscard]] auto get_run(const get_run_request& request, std::string_view principal = embedded_principal) const
      -> std::expected<get_run_response, error>;

  /**
   * @brief List one page of a run's supervised launches from the command-execution ledger (decision 1157).
   * @param request Run identity and page.
   * @param principal Authenticated caller, authorized by run lineage exactly as `get_run` is.
   * @return The page, oldest first, or a classified service failure; a run the
   *   caller may not observe is the same `not_found` an absent run gives.
   */
  [[nodiscard]] auto list_executions(const list_run_executions_request& request,
                                     std::string_view                   principal = embedded_principal) const
      -> std::expected<list_run_executions_response, error>;

  /**
   * @brief Replay committed events after a cursor, or follow until terminal.
   *
   * When `replay_only` is true the call replays events after `after_sequence`
   * and returns immediately.  When `replay_only` is false the call delegates
   * to follow_run with an internal collecting sink and blocks until the run
   * reaches a terminal state; the result contains the same ordered event
   * sequence that follow_run would deliver incrementally.  Documented as
   * buffering; intended for short-lived runs.
   *
   * @param request Versioned Protobuf request; includes run id, cursor, and
   *                replay_only flag.
   * @param principal Authenticated caller principal used for selected-console authorization.
   * @return Ordered replay responses or a classified service failure.
   */
  [[nodiscard]] auto watch_run(const watch_run_request& request, std::string_view principal = embedded_principal) const
      -> std::expected<std::vector<watch_run_response>, error>;

  /**
   * @brief Stream committed and live events to a sink until terminal state or cancellation.
   *
   * Validates the run (returning not_found or invalid_argument BEFORE any sink
   * call), subscribes for per-run hints when a notifier is attached, replays
   * committed events after `after_sequence`, delivers each to @p sink in
   * strictly increasing sequence order, then waits for new commits (via notifier
   * hint or poll interval) and replays the tail, repeating until a terminal
   * event is delivered or @p stop is requested.  Returns success in both the
   * terminal-exit and cancellation cases; returns an error only for validation
   * or store failures.
   *
   * **One-connection-per-user:** when a supervisor is executing the same run on
   * a concurrent connection, this service must be backed by its own separate
   * database handle to the same file.  Sharing a connection with a concurrent
   * writer is a data race.
   *
   * @param request Versioned Protobuf request; run_id and after_sequence are
   *                used; replay_only is ignored.
   * @param sink    Required callback invoked once per event in sequence order;
   *                must not re-enter the service or store, and must be
   *                non-blocking.
   * @param stop    Cancellation token; the follow loop exits cleanly on stop request.
   * @param principal Authenticated caller principal used for selected-console authorization.
   * @return Success after terminal delivery or cancellation, or a classified
   *         service failure.
   */
  [[nodiscard]] auto follow_run(const watch_run_request& request, const event_sink& sink, std::stop_token stop,
                                std::string_view principal = embedded_principal) const -> std::expected<void, error>;
};

} // namespace centurion::service
