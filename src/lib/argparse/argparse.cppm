export module centurion.argparse;

import std;

namespace centurion::argparse {

/**
 * @brief Terminal outcome of a parse: help was requested, or the input was invalid.
 *
 * `help_ == true` carries the generated help text; print it to stdout and exit
 * successfully. `help_ == false` carries a usage error; print it to stderr and
 * exit with a failure code. Messages have no trailing newline.
 */
export struct parse_exit {
  bool        help_{};  /**< True when `--help` was requested rather than a parse failure. */
  std::string message_; /**< Help text or usage-error message. */
};

/**
 * @brief Fluent handle to a declared option or flag.
 *
 * Returned by value from `command::add_option`/`add_flag`; valid only while
 * the owning `command` is alive.
 */
export class option {
  void* _handle{};

  friend class command;

  explicit option(void* handle);

public:
  /** @brief Reject the invocation when this option is absent. */
  auto required() -> option&;

  /**
   * @brief Fall back to an environment variable when the option is absent.
   * @param name Environment variable name.
   */
  auto envname(std::string name) -> option&;

  /**
   * @brief Split a list-valued option (and its environment fallback) on @p separator.
   * @param separator Separator character, e.g. `','`.
   */
  auto delimiter(char separator) -> option&;

  /** @brief Constrain a numeric option to values greater than zero. */
  auto positive() -> option&;
};

struct command_state;

/**
 * @brief One command (or subcommand) in a CLI grammar: named options, flags,
 * positionals, and nested subcommands.
 *
 * A facade over the vendored argument-parsing library; consumers depend only
 * on this module, so the backing library is swappable. Bind targets by
 * reference at declaration time, call `parse` on the root command, then query
 * `parsed()` on subcommands to learn which one was selected. Option names
 * starting with `-` declare flags/options; bare names declare positionals.
 * Every command answers `-h`/`--help`.
 */
export class command {
  std::unique_ptr<command_state> _state;

  explicit command(void* borrowed);

public:
  /**
   * @brief Construct a root command.
   * @param name Program name shown in help and usage lines.
   * @param description One-line summary shown in help.
   */
  command(std::string name, std::string description);

  ~command();

  command(const command&)                    = delete;
  auto operator=(const command&) -> command& = delete;

  /**
   * @brief Declare a nested subcommand.
   * @param name Subcommand verb.
   * @param description One-line summary shown in help.
   * @return The subcommand, owned by this command.
   */
  auto add_subcommand(std::string name, std::string description) -> command&;

  /** @brief Require that exactly one declared subcommand is selected. */
  auto require_subcommand() -> void;

  /** @brief True when this (sub)command was selected by the parsed input. */
  [[nodiscard]] auto parsed() const -> bool;

  /** @brief Render this command's help text (no trailing newline). */
  [[nodiscard]] auto help() const -> std::string;

  /**
   * @brief Declare a boolean flag.
   * @param name Flag name, e.g. `"--once"`.
   * @param target Set to true when the flag is present.
   * @param description Help text.
   */
  auto add_flag(std::string name, bool& target, std::string description) -> option;

  /**
   * @brief Declare a value option bound to @p target.
   * @param name Option name (`"--name"`), or a bare name for a positional.
   * @param target Assigned the parsed value; untouched when absent.
   * @param description Help text.
   */
  auto add_option(std::string name, std::string& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, std::optional<std::string>& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, std::filesystem::path& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, std::optional<std::filesystem::path>& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, unsigned short& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, std::optional<unsigned short>& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, unsigned long& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, unsigned long long& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, std::optional<unsigned long>& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, std::optional<unsigned long long>& target, std::string description) -> option;
  /** @copydoc add_option(std::string,std::string&,std::string) */
  auto add_option(std::string name, std::vector<std::string>& target, std::string description) -> option;

  /**
   * @brief Parse @p arguments (tokens after the program name) against this root command.
   * @param arguments Argument tokens, e.g. `{"run", "start", "--input", "{}"}`.
   * @return Nothing on success; a `parse_exit` for help requests and usage errors.
   */
  auto parse(std::span<const std::string_view> arguments) -> std::expected<void, parse_exit>;
};

} // namespace centurion::argparse
