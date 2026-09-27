/**
 * @file
 * @brief Declares transport-neutral CLI ingress requests, outcomes, and failures.
 *
 * This exceptional private header is the seam shared by conventional TCP/gRPC translation units and the module-based
 * CLI application; it contains no transport execution policy.
 * @see tcp_ingress.hpp
 * @see grpc_ingress.hpp
 */
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace centurion::cli {

/** @brief Stable exit-code bucket for a classified CLI transport failure. */
enum class ingress_error_code {
  unauthenticated,     /**< Authentication is missing or invalid; exit 1. */
  permission_denied,   /**< The authenticated principal lacks authority; exit 1. */
  invalid_argument,    /**< Usage or request content is invalid; exit 2. */
  not_found,           /**< A requested durable entity does not exist; exit 3. */
  already_exists,      /**< A requested durable identity already exists; exit 4. */
  conflict,            /**< Idempotency or optimistic expectations conflict; exit 4. */
  aborted,             /**< A retryable concurrency transaction was aborted; exit 4. */
  failed_precondition, /**< The operation is unavailable in the daemon's current state; exit 5. */
  resource_exhausted,  /**< A bounded request limit was exceeded; exit 5. */
  unavailable,         /**< The daemon is shutting down or unavailable; exit 1. */
  deadline_exceeded,   /**< The request exceeded its operation deadline; exit 1. */
  cancelled,           /**< The daemon cancelled the operation; exit 1. */
  internal,            /**< Unclassified failure; exit 1. */
};

/** @brief Classified failure surfaced by the CLI transport adapter. */
struct ingress_error {
  ingress_error_code code_;    /**< Stable bucket used for exit-code mapping. */
  std::string        message_; /**< Human-readable diagnostic naming the fix, when known. */
};

/**
 * @brief Map an ingress-classified failure to the documented CLI exit-code contract.
 * @param code Ingress-level error classification.
 * @return Documented process exit code in `[1,5]`; never `0`.
 */
auto exit_code_for(ingress_error_code code) noexcept -> int;

/** @brief Parameters for starting a workflow run through the daemon protocol. */
struct start_run_input {
  std::optional<std::string> definition_id_{};  /**< Empty selects the builtin echo definition. */
  std::string                input_json_{"{}"}; /**< Canonical JSON object supplied as workflow input. */
  std::optional<std::string> request_id_{};     /**< Empty generates a fresh UUIDv7 idempotency key. */
};

/** @brief Durable outcome of a CLI-issued start request. */
struct start_run_outcome {
  std::string   run_id_;              /**< Identifier of the created or recovered run. */
  std::string   status_;              /**< Human-readable run status name. */
  std::uint64_t last_event_sequence_; /**< Committed event sequence after the start. */
};

/** @brief Parameters for showing the committed state of a workflow run. */
struct show_run_input {
  std::string run_id_; /**< Identifier of the run to inspect. */
};

/** @brief Durable snapshot of one workflow run printed by `run show`. */
struct show_run_outcome {
  std::string                run_id_;              /**< Run identifier. */
  std::string                status_;              /**< Human-readable durable status name. */
  std::string                input_json_;          /**< Canonical JSON of the run's input. */
  std::optional<std::string> result_json_;         /**< Canonical JSON of the terminal result, when present. */
  std::optional<std::string> error_json_;          /**< Canonical JSON of the terminal error, when present. */
  std::uint64_t              last_event_sequence_; /**< Latest committed history sequence. */
};

/** @brief One supervised launch as `run executions` prints it (decision 1157). */
struct execution_summary {
  std::string                execution_id_;              /**< Execution identity. */
  std::string                kind_;                      /**< `command` or `provider_agent`. */
  std::string                policy_entry_;              /**< Policy entry it ran under. */
  std::optional<std::string> vendor_;                    /**< Provider vendor, when one. */
  std::optional<std::string> model_;                     /**< Provider model, when named. */
  std::optional<std::string> workspace_id_;              /**< Workspace, when it ran in one. */
  std::optional<std::string> terminal_class_;            /**< How it ended; absent while running. */
  std::optional<std::string> process_group_;             /**< Identity-checkpoint group, when published. */
  std::optional<std::string> usage_json_;                /**< Provider usage, when reported. */
  std::optional<std::string> transcript_;                /**< Published id, else staged key, when either exists. */
  std::int64_t               duration_ms_{};             /**< Completed minus started; zero while running. */
  bool                       termination_unconfirmed_{}; /**< Group not confirmed gone. */
};

/** @brief Every launch of one run, oldest first. */
struct list_executions_outcome {
  std::vector<execution_summary> executions_; /**< All pages, concatenated. */
};

/** @brief One committed run event formatted for `run watch`'s line-oriented output. */
struct watch_run_line {
  std::uint64_t              sequence_;       /**< Committed event sequence. */
  std::string                event_type_;     /**< Stable event discriminator, e.g. `workflow.completed`. */
  std::string                payload_json_;   /**< Canonical JSON of the full event. */
  std::optional<std::string> current_status_; /**< Daemon-supplied status on a status-transition event. */
};

/** @brief Sink invoked once per committed event, rejecting any event it cannot durably project. */
using watch_run_line_sink = std::function<std::expected<void, ingress_error>(const watch_run_line&)>;

/** @brief Parameters for following a workflow run's committed events. */
struct watch_run_input {
  std::string                run_id_;             /**< Identifier of the run to follow. */
  std::uint64_t              after_sequence_{};   /**< Exclusive replay cursor. */
  std::optional<std::string> console_session_id_; /**< Selected console authorizing this follow, when applicable. */
};

/** @brief Parameters for daemon authorization of one console-linked run cursor. */
struct prepare_run_follow_input {
  std::string   console_session_id_; /**< Selected durable console. */
  std::string   run_id_;             /**< Linked workflow run. */
  std::uint64_t after_sequence_{};   /**< Exclusive durable event cursor. */
};

/** @brief Daemon-authorized cursor directive for the existing run stream. */
struct prepare_run_follow_outcome {
  std::string   console_session_id_; /**< Authorized durable console. */
  std::string   run_id_;             /**< Authorized linked run. */
  std::uint64_t after_sequence_{};   /**< Accepted exclusive cursor. */
  std::uint64_t current_sequence_{}; /**< Durable head when authorization occurred. */
};

} // namespace centurion::cli
