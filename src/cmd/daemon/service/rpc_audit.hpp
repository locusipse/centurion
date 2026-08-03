/**
 * @file
 * @brief Declares transport-neutral RPC audit context and recording.
 *
 * Every listener and embedded adapter uses this private boundary around canonical dispatch so audit identity and
 * redaction do not vary by transport.
 * @see rpc_dispatch.hpp
 * @see rpc_semantics.hpp
 */
#pragma once

#include "rpc_semantics.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace centurion::store {
class rpc_audit_repository;
} // namespace centurion::store

namespace centurion::service {

/** @brief Transport a recorded RPC arrived on (mirrors the durable audit column, ADR-0032). */
enum class audit_transport { embedded, loopback, grpc_in_process, unix, tls };

/**
 * @brief Reduce one identity or reference to a stable, non-reversible digest reference.
 *
 * ADR-0032:183 permits audit to retain "only redacted reference or version
 * digests". This maps any principal or credential-bearing value to a stable
 * `sha256:<128-bit hex prefix>` reference: the same input always yields the same
 * reference (so an operator can still correlate calls by principal) while the raw
 * credential, token, path, or content can never be recovered from the audit log.
 * @param value Value to redact; may contain sensitive bytes.
 * @return A stable non-reversible reference token safe to persist.
 */
[[nodiscard]] auto redact_reference(std::string_view value) -> std::string;

/** @brief Fresh canonical UUIDv7 source for audit entry identities. */
using audit_id_source = std::function<std::string()>;

/**
 * @brief Records redacted RPC authorization and termination audit evidence (ADR-0032).
 *
 * One entry captures the authorization decision (allow/deny) for one RPC and, for
 * an admitted call, its canonical terminal outcome (success, a canonical error
 * class, or a stream-overflow termination). Every persisted field is redacted
 * before it reaches the durable store: the principal is reduced to a stable
 * reference, the peer metadata is empty, and only caller-supplied durable entity
 * references (never filesystem paths or content) are recorded as the target.
 */
class rpc_audit_recorder {
  store::rpc_audit_repository* _repository;
  audit_id_source             _identifiers;
  clock_source                _clock;

public:
  /**
   * @brief Attach the recorder to its durable append-only audit repository.
   * @param repository Durable audit repository that must outlive this recorder.
   * @param identifiers Canonical UUIDv7 source; an empty source uses a fresh CSPRNG-backed generator.
   * @param clock Decision-time source; an empty source uses the system clock.
   */
  explicit rpc_audit_recorder(store::rpc_audit_repository& repository, audit_id_source identifiers = {},
                              clock_source clock = {});

  /** @brief Immutable per-call inputs available at the authorization boundary. */
  struct call {
    rpc_operation                   operation_;                            /**< Canonical operation identity. */
    std::string_view                principal_;                            /**< Raw principal; redacted before persistence. */
    audit_transport                 transport_{audit_transport::embedded}; /**< Transport the call arrived on. */
    std::optional<std::string_view> target_kind_{};                        /**< Authorized resource kind, when scoped. */
    std::optional<std::string_view> target_id_{};                          /**< Durable entity reference; never a path. */
    std::optional<std::int64_t>     rpc_request_id_{};                     /**< Related idempotent ledger row, when present. */
  };

  /**
   * @brief Record a refused authorization: the capability gate denied the call.
   * @param invocation Redacted per-call inputs.
   * @param denial Classified authorization failure whose code is recorded as the status.
   * @return Nothing, or a classified failure from the durable store.
   */
  auto record_denied(const call& invocation, const error& denial) -> std::expected<void, error>;

  /**
   * @brief Record an admitted authorization together with its canonical terminal outcome.
   * @param invocation Redacted per-call inputs.
   * @param outcome Terminal result: success records `ok`; a failure records its canonical
   *        class, and a stream operation additionally records the matching stream termination.
   * @return Nothing, or a classified failure from the durable store.
   */
  auto record_completed(const call& invocation, const std::expected<void, error>& outcome) -> std::expected<void, error>;
};

} // namespace centurion::service
