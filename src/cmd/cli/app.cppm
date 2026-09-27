/**
 * @file
 * @brief Defines the top-level Centurion CLI command model and runner.
 *
 * The module owns command-line parsing and public invocation options and composes protocol ingress with the REPL and
 * TUI application layers.
 * @see centurion.cli.repl
 * @see centurion.cli.tui_runtime
 */
export module centurion.cli;

import std;

namespace centurion::cli {

/** @brief Flags specific to `run start`. */
export struct start_run_flags {
  std::optional<std::string> definition_id_{};  /**< `--definition <id>`; empty selects the builtin default. */
  std::string                input_json_{"{}"}; /**< `--input <json>`; canonical JSON object, defaults to `{}`. */
  std::optional<std::string> request_id_{};     /**< `--request-id <uuidv7>`; empty generates a fresh id. */
};

/** @brief Flags specific to `run show`. */
export struct show_run_flags {
  std::string run_id_{}; /**< Positional `<run-id>` to inspect. */
};

/** @brief Flags specific to `run watch`. */
export struct watch_run_flags {
  std::string                  run_id_{}; /**< Positional `<run-id>` to follow. */
  std::optional<std::uint64_t> after_{};  /**< `--after <sequence>`; exclusive replay cursor. */
};

/** @brief Selected `run` subcommand. */
export enum class subcommand {
  run_start,            /**< `centurion run start`. */
  run_show,             /**< `centurion run show`. */
  run_executions,       /**< `centurion run executions`: the run's supervised launches (decision 1157). */
  run_watch,            /**< `centurion run watch`. */
  repl,                 /**< `centurion repl`. */
  tui,                  /**< `centurion tui`. */
  workspace_list,       /**< `centurion workspace list`. */
  workspace_select,     /**< `centurion workspace select`. */
  workspace_register,   /**< `centurion workspace register`. */
  workspace_unregister, /**< `centurion workspace unregister`. */
};

/** @brief One fully parsed `centurion run <subcommand>` invocation. */
export struct parsed_command {
  subcommand                           command_{subcommand::run_start}; /**< Selected subcommand. */
  std::optional<std::filesystem::path> config_directory_override_{};    /**< `--config-dir <path>`; overrides `~/.centurion`
                                                                           for TCP endpoint/token discovery. Primarily tests. */
  start_run_flags            start_{};                                  /**< Populated when `command_ == run_start`. */
  show_run_flags             show_{};                                   /**< Populated for `run_show` and `run_executions`. */
  watch_run_flags            watch_{};                                  /**< Populated when `command_ == run_watch`. */
  std::optional<std::string> repl_session_id_{};                        /**< `--session <id>` for explicit REPL resume. */
  std::optional<std::string> tui_session_id_{};                         /**< `--session <id>` for explicit TUI resume. */
  std::string                workspace_id_{};                           /**< Explicit workspace identity. */
  std::uint64_t              workspace_revision_{};                     /**< Expected workspace revision. */
  std::optional<std::string> workspace_session_id_{};                   /**< Explicit console identity for selection. */
  std::optional<std::string> workspace_path_{};                         /**< Host-native root sent only to the daemon. */
  std::optional<std::string> workspace_daemon_path_{};                  /**< Stack-authority daemon mount target. */
  std::optional<std::string> workspace_name_{};                         /**< Optional safe display name. */
  std::optional<std::string> workspace_request_id_{};                   /**< Stack-authority durable request identity. */
  std::string                workspace_mode_{};                         /**< Explicit registration authority mode. */
  std::optional<std::string> help_text_{}; /**< Set when `--help` was requested; print to stdout and exit 0. */
};

/**
 * @brief Parse `centurion` arguments (excluding argv[0]) into one command.
 * @param arguments Tokens after the executable name, e.g. `{"run", "start", "--input", "{}"}`.
 * @return Parsed command, or a human-readable usage diagnostic (maps to exit code 2).
 */
export auto parse_arguments(std::span<const std::string_view> arguments) -> std::expected<parsed_command, std::string>;

/**
 * @brief Execute a parsed command through the daemon protocol.
 *
 * `run show` prints the committed status, input, result/error, and last event
 * sequence for a run.  `run watch` streams one line per committed event from
 * an optional `--after` cursor until the terminal event (task cli-run-show,
 * task cli-run-watch); a SIGINT delivered while `run watch` is in flight
 * requests the follow loop's stop source so Ctrl-C exits promptly and
 * cleanly, returning exit code 0.
 *
 * @param command Parsed subcommand and flags.
 * @param out     Stream receiving normal command output (run id, status, etc).
 * @param err     Stream receiving diagnostics.
 * @return Process exit code per the documented service error taxonomy
 *         (0 success, 1 internal, 2 invalid argument/usage, 3 not-found,
 *         4 conflict, 5 failed-precondition).
 */
export auto dispatch(const parsed_command& command, std::ostream& out, std::ostream& err) -> int;

/**
 * @brief Request the currently in-flight `run watch` follow loop to stop.
 *
 * This produces the same outcome a delivered SIGINT does during `run watch`:
 * the follow loop's stop token is requested and the loop drains promptly.
 * Tests use this to simulate SIGINT instead of raising a real signal
 * in-process. Unlike the real-signal path (which routes through a signal-safe
 * flag observed by a watcher thread), this call requests the in-flight follow
 * loop's stop source directly under a mutex, so it never races the watcher's
 * read of that flag. A call while no `run watch` dispatch is in flight finds
 * no active stop source and has no observable effect.
 */
export auto request_watch_stop() -> void;

/**
 * @brief Parse and dispatch one argument list, without touching process argv.
 * @param arguments Tokens after the executable name.
 * @param out       Stream receiving normal command output.
 * @param err       Stream receiving diagnostics.
 * @return Process exit code; usage/parse failures return 2.
 */
export auto run_arguments(std::span<const std::string_view> arguments, std::ostream& out, std::ostream& err) -> int;

/**
 * @brief CLI entry point; a bare interactive-terminal invocation opens the TUI.
 *
 * Root-level flags that select no verb — `--session`, or `--config-dir` with
 * nothing after it — are interpreted as TUI options. A leading flag followed
 * by a verb is that verb's invocation, since a root-declared global option may
 * be written on either side of it: `centurion --config-dir <path> run show
 * <id>` and `centurion run show <id> --config-dir <path>` are the same
 * command. Redirected bare invocations retain the noninteractive usage error.
 * @param argc Argument count, as received by `main`.
 * @param argv Argument vector, as received by `main`.
 * @return Process exit code.
 */
export auto run(int argc, char** argv) -> int;

} // namespace centurion::cli
