#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>

// This header is deliberately free of Protocol Buffer and `centurion.store`
// types so it can be included from the `centurion.cli` module unit without
// dragging generated headers or a module-attached forward declaration into a
// named-module translation unit. The implementation (ingress.cpp) is a plain
// (non-module) translation unit that owns the Protobuf and store boundary,
// the same pattern `centurion::daemon` uses for its ingress.{hpp,cpp}.

namespace centurion::cli {

/**
 * @brief Stable exit-code bucket for a classified CLI failure.
 *
 * Mirrors `centurion::service::error_code` one-for-one (Decision 659: CLI
 * exit codes mirror the service error taxonomy) plus `failed_precondition`
 * for the CLI-owned "database is missing or uninitialized" check, which the
 * embedded service never observes because it is performed before any
 * repository call.
 */
enum class ingress_error_code {
  invalid_argument,    /**< Usage or request content is invalid; exit 2. */
  not_found,           /**< A requested durable entity does not exist; exit 3. */
  conflict,            /**< Idempotency or optimistic expectations conflict; exit 4. */
  failed_precondition, /**< The database is missing or not initialized; exit 5. */
  internal,            /**< Unclassified failure; exit 1. */
};

/** @brief Classified failure surfaced by the CLI-to-service bridge. */
struct ingress_error {
  ingress_error_code code_;    /**< Stable bucket used for exit-code mapping. */
  std::string        message_; /**< Human-readable diagnostic naming the fix, when known. */
};

/**
 * @brief Parameters for starting a workflow run through the embedded service.
 */
struct start_run_input {
  std::filesystem::path      database_path_;     /**< Path to a daemon-initialized SQLite database. */
  std::optional<std::string> definition_id_{};    /**< Empty selects the builtin echo definition. */
  std::string                input_json_{"{}"};   /**< Canonical JSON object supplied as workflow input. */
  std::optional<std::string> request_id_{};       /**< Empty generates a fresh UUIDv7 idempotency key. */
};

/** @brief Durable outcome of a CLI-issued start request. */
struct start_run_outcome {
  std::string   run_id_;              /**< Identifier of the created or recovered run. */
  std::string   status_;              /**< Human-readable run status name. */
  std::uint64_t last_event_sequence_; /**< Committed event sequence after the start. */
};

/**
 * @brief Confirm the database at @p database_path is present and initialized.
 *
 * Implements Decision 661: the CLI never creates or migrates a database. This
 * performs the minimal check the CLI is willing to make (file exists, opens,
 * and its schema answers a benign read) without touching migrations.
 *
 * @param database_path Path to the SQLite database the CLI is about to open.
 * @return Success, or a `failed_precondition` error naming the path and the
 *         `centuriond --migrate-only` fix.
 */
auto check_database_ready(const std::filesystem::path& database_path) -> std::expected<void, ingress_error>;

/**
 * @brief Start a workflow run through the embedded Protobuf application service.
 * @param input Database path, optional definition override, input, and idempotency key.
 * @return Durable start outcome, or a classified ingress_error.
 */
auto start_run(const start_run_input& input) -> std::expected<start_run_outcome, ingress_error>;

/** @brief Parameters for showing the committed state of a workflow run. */
struct show_run_input {
  std::filesystem::path database_path_; /**< Path to a daemon-initialized SQLite database. */
  std::string            run_id_;         /**< Identifier of the run to inspect. */
};

/** @brief Durable snapshot of one workflow run printed by `run show`. */
struct show_run_outcome {
  std::string                run_id_;              /**< Run identifier. */
  std::string                status_;              /**< Human-readable durable status name. */
  std::string                input_json_;           /**< Canonical JSON of the run's input. */
  std::optional<std::string> result_json_;         /**< Canonical JSON of the terminal result, when present. */
  std::optional<std::string> error_json_;          /**< Canonical JSON of the terminal error, when present. */
  std::uint64_t               last_event_sequence_; /**< Latest committed history sequence. */
};

/**
 * @brief Retrieve the committed status, input, result/error, and last event
 * sequence for one run (task cli-run-show).
 * @param input Database path and run id.
 * @return Durable snapshot, or a classified ingress_error (not_found when the
 *         run id does not exist).
 */
auto show_run(const show_run_input& input) -> std::expected<show_run_outcome, ingress_error>;

/** @brief One committed run event formatted for `run watch`'s line-oriented output. */
struct watch_run_line {
  std::uint64_t sequence_;     /**< Committed event sequence. */
  std::string    event_type_;   /**< Stable event discriminator, e.g. "workflow.completed". */
  std::string    payload_json_; /**< Canonical JSON of the full event. */
};

/** @brief Sink invoked once per committed event, in strictly increasing sequence order. */
using watch_run_line_sink = std::function<void(const watch_run_line&)>;

/** @brief Parameters for following a workflow run's committed events. */
struct watch_run_input {
  std::filesystem::path     database_path_;                                  /**< Path to a daemon-initialized SQLite database. */
  std::string                run_id_;                                          /**< Identifier of the run to follow. */
  std::uint64_t              after_sequence_{};                                /**< Exclusive replay cursor. */
  std::chrono::milliseconds poll_interval_{std::chrono::milliseconds{250}}; /**< Poll-fallback interval (Q795: default 250 ms). */
};

/**
 * @brief Stream committed events for one run to @p sink until terminal or
 * stopped (task cli-run-watch).
 *
 * Opens its own database connection (one-connection-per-user; see the tech
 * spec's Concurrency and lifecycle section) and follows with no in-process
 * notifier attached, so live delivery uses the SQLite poll-fallback path at
 * @p watch_run_input::poll_interval_.  Validates the run exists before any
 * sink call; returns success both when the terminal event is delivered and
 * when @p stop is requested (Decision 658: live following composes cursor
 * replay; sequence defines order).
 *
 * @param input Database path, run id, cursor, and poll interval.
 * @param sink  Invoked once per event, in sequence order.
 * @param stop  Cancellation token; a stop request drains promptly and exits cleanly.
 * @return Success, or a classified ingress_error (not_found before any delivery
 *         when the run id does not exist).
 */
auto watch_run(const watch_run_input& input, const watch_run_line_sink& sink, std::stop_token stop)
    -> std::expected<void, ingress_error>;

} // namespace centurion::cli
