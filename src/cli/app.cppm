export module centurion.cli;

import std;

namespace centurion::cli {

/** @brief Flags specific to `run start`. */
export struct start_run_flags {
  std::optional<std::string> definition_id_{}; /**< `--definition <id>`; empty selects the builtin default. */
  std::string                input_json_{"{}"}; /**< `--input <json>`; canonical JSON object, defaults to `{}`. */
  std::optional<std::string> request_id_{};      /**< `--request-id <uuidv7>`; empty generates a fresh id. */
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
  run_start, /**< `centurion run start`. */
  run_show,  /**< `centurion run show`. */
  run_watch, /**< `centurion run watch`. */
};

/** @brief One fully parsed `centurion run <subcommand>` invocation. */
export struct parsed_command {
  subcommand            command_{subcommand::run_start}; /**< Selected subcommand. */
  std::filesystem::path database_path_{};                /**< `--database <path>`; required for every subcommand. */
  start_run_flags        start_{};                        /**< Populated when `command_ == run_start`. */
  show_run_flags          show_{};                          /**< Populated when `command_ == run_show`. */
  watch_run_flags         watch_{};                         /**< Populated when `command_ == run_watch`. */
};

/**
 * @brief Parse `centurion` arguments (excluding argv[0]) into one command.
 * @param arguments Tokens after the executable name, e.g. `{"run", "start", "--database", "x.db"}`.
 * @return Parsed command, or a human-readable usage diagnostic (maps to exit code 2).
 */
export auto parse_arguments(std::span<const std::string_view> arguments) -> std::expected<parsed_command, std::string>;

/**
 * @brief Execute a parsed command against the embedded service.
 *
 * `run show` and `run watch` are dispatch-only stubs in this slice: once the
 * database precondition is confirmed they report "not implemented" rather
 * than performing their documented behavior (tasks cli-run-show,
 * cli-run-watch).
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
 * @brief Parse and dispatch one argument list, without touching process argv.
 * @param arguments Tokens after the executable name.
 * @param out       Stream receiving normal command output.
 * @param err       Stream receiving diagnostics.
 * @return Process exit code; usage/parse failures return 2.
 */
export auto run_arguments(std::span<const std::string_view> arguments, std::ostream& out, std::ostream& err) -> int;

/**
 * @brief CLI entry point.
 * @param argc Argument count, as received by `main`.
 * @param argv Argument vector, as received by `main`.
 * @return Process exit code.
 */
export auto run(int argc, char** argv) -> int;

} // namespace centurion::cli
