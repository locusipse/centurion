/**
 * @file
 * @brief Declares the Protobuf-free value types `centurion.client` exports (ADR-0042, task 6471).
 *
 * This is a plain (non-module) header, included both from `client.cppm`'s global module fragment -- which
 * re-exports each type with `export using` so importers see them as ordinary module members -- and from
 * `client_bridge.hpp`/`client_bridge.cpp`, the plain-TU implementation that reaches generated Protobuf/gRPC headers
 * directly. Keeping these types out of the module purview itself is what lets a plain translation unit define the
 * `centurion::client::bridge` functions declared against them: an entity declared *inside* a module's purview
 * (exported or not) can only be defined by a unit of that same module, and generated Protobuf headers cannot compile
 * inside one on the pinned toolchain (`docs/transport.md`'s "invariant that shapes everything") -- so the types this
 * boundary crosses must live here, in the true global module, instead.
 * @see client.cppm
 * @see client_bridge.hpp
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace centurion::client {

/** @brief Stable classification of a client-observed transport or service failure. */
enum class error_code {
  unauthenticated,     /**< Authentication is missing or invalid. */
  permission_denied,   /**< The authenticated principal lacks authority. */
  invalid_argument,    /**< Usage or request content is invalid. */
  not_found,           /**< A requested durable entity does not exist, or is not visible to this principal. */
  already_exists,      /**< A requested durable identity already exists. */
  conflict,            /**< An idempotency identity was reused with changed input (ADR-0047) -- deterministic and
                            durable, never retryable with the same input: a caller MUST NOT retry on this code.
                            The gRPC status *code* collapses this onto the same `ABORTED` value as `aborted` (see
                            `aborted` below); this client recovers the distinction from `ErrorDetail.code` carried
                            in `grpc::Status::error_details()`, which `classify()` decodes. */
  aborted,             /**< A retryable concurrency transaction was aborted. Note: on `start_run`/`start_bundle_run`,
                            a caller must NOT treat every `aborted` as unconditionally retryable by assuming it is
                            never an idempotency conflict -- `classify()` reports `conflict` (not `aborted`) whenever
                            the decoded `ErrorDetail.code` says so; `aborted` here is reported only when the detail
                            was absent, unparseable, or genuinely `ERROR_CODE_ABORTED`. */
  failed_precondition, /**< The operation is unavailable in the daemon's current state. */
  resource_exhausted,  /**< A bounded request limit was exceeded. */
  unavailable,         /**< The daemon is shutting down, unavailable, or the required capability is not advertised. */
  deadline_exceeded,   /**< The request exceeded its operation deadline. */
  cancelled,           /**< The caller or the daemon cancelled the operation. */
  unimplemented,       /**< The transport has no route to this operation at all: reported, never guessed. */
  internal,            /**< Unclassified failure. */
};

/** @brief Classified failure surfaced by this client. */
struct error {
  error_code  code_;    /**< Stable classification bucket. */
  std::string message_; /**< Human-readable diagnostic, when known. */
};

/**
 * @brief A resolved, authenticated Unix or mutual-TLS gRPC endpoint.
 *
 * Field order matters beyond readability: `target_` and `deadline_` come
 * first so a Unix-only caller (every non-console bundle scenario this client
 * serves today) can designated-initialize just those two and let the TLS
 * fields trail on their defaults without tripping
 * `-Wmissing-designated-field-initializers`.
 */
struct endpoint {
  std::string               target_;                             /**< Literal gRPC Unix or TLS target. */
  std::chrono::milliseconds deadline_{std::chrono::seconds{30}}; /**< Bounded caller deadline for a unary call. */
  bool                      tls_{};                              /**< Whether mutual TLS credentials are required. */
  std::filesystem::path     trust_roots_{};                      /**< TLS server trust roots. */
  std::filesystem::path     certificate_{};                      /**< TLS client certificate chain. */
  std::filesystem::path     private_key_{};                      /**< TLS client private key. */
};

/** @brief Durable projection of one workflow run, transport-neutral. */
struct run_snapshot {
  std::string                run_id_;              /**< Run identifier. */
  std::string                status_;              /**< Canonical durable status name. */
  std::string                input_json_;          /**< Canonical JSON of the run's durable input. */
  std::optional<std::string> result_json_;         /**< Canonical JSON of the terminal result, when present. */
  std::optional<std::string> error_json_;          /**< Canonical JSON of the terminal error, when present. */
  std::uint64_t              last_event_sequence_; /**< Latest committed history sequence. */
};

/** @brief Parameters for starting a workflow run through `StartRun`. */
struct start_run_input {
  std::optional<std::string> definition_id_{};  /**< Empty selects the builtin echo definition. */
  std::string                input_json_{"{}"}; /**< Canonical JSON object supplied as workflow input. */
  std::optional<std::string> request_id_{};     /**< Empty generates a fresh UUIDv7 idempotency key. */
};

/** @brief Frozen host-installed bundle identity returned with an admitted or replayed bundle run. */
struct bundle_snapshot {
  std::string   id_;                     /**< Immutable bundle row identifier. */
  std::string   name_;                   /**< Bundle name. */
  std::uint64_t version_{};              /**< Bundle version. */
  std::string   qualified_name_;         /**< `name@version` selector. */
  std::string   workflow_definition_id_; /**< Frozen workflow definition the bundle starts. */
  std::string   input_contract_sha256_;  /**< Digest of the bundle's declared input contract. */
  bool          published_{};            /**< Whether this is the version a start selecting no version resolves to. */
};

/** @brief Parameters for starting a host-installed bundle through `StartBundleRun`, without a console session. */
struct start_bundle_run_input {
  std::string   bundle_name_;      /**< Selected bundle name. */
  std::uint64_t bundle_version_{}; /**< Selected bundle version; leave zero when selecting the published one. */
  /** Select whichever version the host published instead of naming one; refused together with a non-zero version. */
  bool                       use_published_version_{};
  std::string                input_json_{"{}"}; /**< Canonical JSON object supplied as workflow input. */
  std::optional<std::string> request_id_{};     /**< Empty generates a fresh UUIDv7 idempotency key. */
  std::optional<bool>        auto_resume_{};    /**< Optional auto-resume override. */
};

/** @brief The admitted or replayed run together with the frozen bundle that admitted it. */
struct start_bundle_run_outcome {
  run_snapshot    run_;    /**< Admitted or replayed run. */
  bundle_snapshot bundle_; /**< Frozen bundle that admitted it. */
};

/** @brief Bounded page selection for `ListWorkflowBundles`. */
struct list_workflow_bundles_input {
  std::uint32_t page_size_{};  /**< Zero selects the service default. */
  std::string   page_token_{}; /**< Opaque continuation token from a prior page. */
};

/** @brief One authorized, stably ordered page of installed bundles. */
struct list_workflow_bundles_outcome {
  std::vector<bundle_snapshot> bundles_;         /**< Bundles this principal may start. */
  std::string                  next_page_token_; /**< Empty when this is the last page. */
};

/** @brief Page selection for `ListRunExecutions` (decision 1157). */
struct list_run_executions_input {
  std::string   run_id_;       /**< Run whose launches to list. */
  std::uint32_t page_size_{};  /**< Zero selects the service default. */
  std::string   page_token_{}; /**< Opaque continuation token from a prior page. */
};

/** @brief One supervised launch as the daemon's command-execution ledger records it. */
struct run_execution {
  std::string                 execution_id_;              /**< Execution identity. */
  std::string                 activity_id_;               /**< Owning activity. */
  std::string                 attempt_id_;                /**< Attempt that launched it. */
  std::optional<std::string>  workspace_id_;              /**< Workspace it ran in, when it ran in one. */
  std::string                 kind_;                      /**< `command` or `provider_agent`. */
  std::string                 policy_entry_;              /**< Policy entry it was admitted under. */
  std::string                 policy_digest_;             /**< That revision's digest. */
  std::optional<std::string>  vendor_;                    /**< Provider vendor, for a provider launch. */
  std::optional<std::string>  model_;                     /**< Provider model, when named. */
  std::optional<std::string>  process_group_;             /**< From the identity checkpoint, when published. */
  std::int64_t                started_at_ms_{};           /**< Start, epoch milliseconds. */
  std::optional<std::int64_t> completed_at_ms_;           /**< End, epoch milliseconds; absent while running. */
  std::optional<std::string>  terminal_class_;            /**< How it ended; absent while running. */
  std::optional<std::int64_t> exit_status_;               /**< Exit status, when it exited. */
  std::optional<std::int64_t> termination_signal_;        /**< Signal, when one ended it. */
  std::uint64_t               standard_output_bytes_{};   /**< Stdout bytes kept. */
  std::uint64_t               standard_error_bytes_{};    /**< Stderr bytes kept. */
  bool                        output_truncated_{};        /**< Stdout hit its ceiling. */
  bool                        error_truncated_{};         /**< Stderr hit its ceiling. */
  bool                        termination_unconfirmed_{}; /**< Group not confirmed gone. */
  std::optional<std::string>  usage_json_;                /**< Provider-reported usage, when any. */
  std::optional<std::string>  transcript_artifact_id_;    /**< Published transcript, when published. */
  std::optional<std::string>  transcript_staged_key_;     /**< Staged transcript key, when staged. */
  std::string                 network_access_;            /**< Admitted network posture. */
};

/** @brief One oldest-first page of a run's launches. */
struct list_run_executions_outcome {
  std::vector<run_execution> executions_;      /**< This page. */
  std::string                next_page_token_; /**< Empty when this is the last page. */
};

/** @brief Whether the non-console bundle surface is armed on the resolved transport. */
enum class capability_readiness { ready, unsupported };

/** @brief One committed run event, formatted for a caller-provided sink. */
struct run_event {
  std::uint64_t              sequence_;       /**< Committed event sequence. */
  std::string                event_type_;     /**< Stable event discriminator, e.g. `workflow.completed`. */
  std::string                payload_json_;   /**< Canonical JSON of the full event. */
  std::optional<std::string> current_status_; /**< Daemon-supplied status on a status-transition event. */
};

/** @brief Sink invoked once per committed event; rejecting an event stops the follow with that failure. */
using run_event_sink = std::function<std::expected<void, error>(const run_event&)>;

/**
 * @brief One armed cancellation registration; destroying it disarms.
 *
 * Exists so `client_bridge.cpp` -- a plain translation unit by necessity, because generated Protobuf/gRPC headers
 * do not compile inside a module unit -- never instantiates `std::stop_callback` itself. That matters beyond
 * tidiness: on the pinned Linux toolchain the libc++ machinery a `std::stop_callback` instantiation reaches
 * (`__atomic_unique_lock::__set_locked_bit`, a `_LIBCPP_HIDE_FROM_ABI static constexpr` member that lives in no
 * libc++ library) was *referenced* by that plain translation unit without being *emitted* by it, leaving
 * `libcenturion_client.a` with an undefined symbol. Every in-tree executable resolved it by accident, because it
 * also linked `centurion::runtime`, `centurion::async` or another Centurion archive that does emit it -- but a
 * consumer that links `centurion::client` alone, which is exactly what this target's boundary promises, could not
 * link at all. `tests/source_consumer/extension_fixture/` is the only link in the repository that exercises that
 * promise, and it is how this was found.
 * @see client.cpp
 */
class cancellation_registration {
public:
  cancellation_registration()                                                    = default;
  virtual ~cancellation_registration()                                           = default;
  cancellation_registration(const cancellation_registration&)                    = delete;
  cancellation_registration(cancellation_registration&&)                         = delete;
  auto operator=(const cancellation_registration&) -> cancellation_registration& = delete;
  auto operator=(cancellation_registration&&) -> cancellation_registration&      = delete;
};

/**
 * @brief The caller's cancellation signal, as the plain translation unit sees it.
 *
 * `centurion.client`'s exported `watch_run` still takes a `std::stop_token`; `client.cpp` adapts it to this
 * interface, so the `std::stop_callback` is instantiated in a module implementation unit instead.
 */
class cancellation_source {
public:
  cancellation_source()                                              = default;
  virtual ~cancellation_source()                                     = default;
  cancellation_source(const cancellation_source&)                    = delete;
  cancellation_source(cancellation_source&&)                         = delete;
  auto operator=(const cancellation_source&) -> cancellation_source& = delete;
  auto operator=(cancellation_source&&) -> cancellation_source&      = delete;

  /** @brief Report whether cancellation has already been requested. */
  [[nodiscard]] virtual auto stop_requested() const -> bool = 0;

  /**
   * @brief Arm @p action for as long as the returned registration lives.
   * @param action Invoked once if cancellation is requested while armed, on the requesting thread.
   * @return Registration whose destruction disarms @p action, exactly as a scoped `std::stop_callback` would.
   */
  [[nodiscard]] virtual auto on_stop(std::function<void()> action) const -> std::unique_ptr<cancellation_registration> = 0;
};

/** @brief Parameters for `CancelRun` through selected-console lineage. */
struct cancel_run_input {
  /** Selected durable console session; EMPTY for a bundle-admitted run, which
      has no console link and is authorized by its admission (ADR-0057). */
  std::string                console_session_id_;
  std::string                run_id_;                    /**< Run to cancel. */
  std::uint64_t              expected_event_sequence_{}; /**< Optimistic expected cursor. */
  std::optional<std::string> request_id_{};              /**< Empty generates a fresh UUIDv7 idempotency key. */
};

/** @brief Stable original-or-achieved-state outcome of a run-control operation. */
struct control_outcome {
  run_snapshot run_;              /**< Run after the control operation settled. */
  bool         replayed_{};       /**< Whether this reproduced a previously committed decision. */
  bool         achieved_state_{}; /**< Whether the requested state was already the durable state. */
};

/** @brief Parameters for `AnswerInteraction` through selected-console lineage. */
struct answer_interaction_input {
  std::string                  console_session_id_;      /**< Selected durable console session. */
  std::string                  interaction_id_;          /**< Interaction to answer. */
  std::string                  answer_;                  /**< Non-empty UTF-8 answer content. */
  std::optional<std::uint64_t> expected_run_sequence_{}; /**< Optional optimistic expected run cursor. */
  std::optional<std::string>   request_id_{};            /**< Empty generates a fresh UUIDv7 idempotency key. */
};

/** @brief Stable original-or-achieved-state outcome of answering one interaction. */
struct answer_interaction_outcome {
  std::string   interaction_id_;       /**< Answered interaction identifier. */
  std::string   status_;               /**< Canonical terminal or pending status name. */
  std::uint64_t run_event_sequence_{}; /**< Run event sequence the answer committed at. */
  bool          run_released_{};       /**< Whether the parked run resumed as a result. */
  bool          replayed_{};           /**< Whether this reproduced a previously committed decision. */
  bool          achieved_state_{};     /**< Whether the requested state was already the durable state. */
};

} // namespace centurion::client
