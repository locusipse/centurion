/**
 * @file
 * @brief Declares console command descriptors, parsing, and completion results.
 *
 * The REPL/TUI protocol and console engine share this private catalog so help, completion, ambiguity, and dispatch use
 * one authoritative command grammar.
 * @see console_engine.hpp
 * @see console_service.hpp
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace centurion::service {

/** @brief Stable failure classes produced by the daemon-owned slash-command parser. */
enum class command_parse_error_code { malformed, unknown, ambiguous, forbidden_syntax, resource_exhausted };

/** @brief One structured slash-command parsing failure. */
struct command_parse_error {
  command_parse_error_code   code_;        /**< Stable machine-readable classification. */
  std::string                message_;     /**< Redacted operator-facing diagnostic. */
  std::size_t                byte_offset_; /**< Byte offset at which parsing failed. */
  std::vector<std::string>   candidates_;  /**< Sorted canonical command keys that can resolve the failure. */
  std::optional<std::string> help_key_;    /**< Most specific canonical help key, when known. */
};

/** @brief One argument advertised by the versioned daemon command catalog. */
struct command_argument {
  std::string              name_;       /**< Stable argument name. */
  bool                     required_{}; /**< Whether invocation requires the argument. */
  bool                     repeated_{}; /**< Whether the final argument consumes remaining tokens. */
  std::vector<std::string> candidates_; /**< Sorted fixed-value completion candidates. */
};

/** @brief One immutable entry in the daemon-owned command catalog. */
struct command_descriptor {
  std::string                   key_;                 /**< Stable dot-separated command key. */
  std::vector<std::string>      path_;                /**< Canonical slash-command path components. */
  std::string                   summary_;             /**< Short renderer-neutral help summary. */
  std::string                   usage_;               /**< Canonical renderer-neutral usage. */
  bool                          mutating_{};          /**< Whether successful dispatch may change durable domain state. */
  bool                          available_{};         /**< Whether this daemon build can execute the command. */
  std::optional<std::string>    required_capability_; /**< Capability required when execution is unavailable. */
  std::vector<command_argument> arguments_;           /**< Ordered argument and completion metadata. */
};

/** @brief Versioned immutable daemon command catalog. */
struct command_catalog {
  std::uint32_t                   version_{}; /**< Catalog compatibility version. */
  std::vector<command_descriptor> commands_;  /**< Commands sorted by stable key. */
};

/** @brief Fully resolved daemon command invocation. */
struct command_invocation {
  const command_descriptor* descriptor_{}; /**< Catalog descriptor owned by the process-static catalog. */
  std::vector<std::string>  arguments_;    /**< Lexically decoded arguments without expansion. */
};

/**
 * @brief Return the immutable command catalog used for parsing, help, and completion.
 * @return Process-lifetime catalog with stable keys and deterministic ordering.
 */
[[nodiscard]] auto daemon_command_catalog() noexcept -> const command_catalog&;

/**
 * @brief Parse one complete slash command without shell or model interpretation.
 * @param input Bounded UTF-8 command input beginning with `/` after no implicit trimming.
 * @return Resolved invocation or structured lexical/catalog failure.
 */
[[nodiscard]] auto parse_daemon_command(std::string_view input) -> std::expected<command_invocation, command_parse_error>;

/**
 * @brief Produce deterministic catalog-derived completion candidates.
 * @param input Partial slash-command input.
 * @return Sorted unique canonical command paths or fixed argument values.
 */
[[nodiscard]] auto complete_daemon_command(std::string_view input) -> std::vector<std::string>;

} // namespace centurion::service
