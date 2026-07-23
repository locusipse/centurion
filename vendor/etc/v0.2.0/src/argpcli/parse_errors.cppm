export module etc.argpcli:parse_errors;

import :names;
import :declaration;
import :input;
import :parser;
import :option_grammar;
import :positional_grammar;
import std;

// ---------------------------------------------------------------------------
// Canonical parse-error model
//
// This partition is the fifth Milestone-2 (allocation-free parser core) stage
// (roadmap slug `parse-errors`). The three grammar stages that precede it each
// emit their own narrow, stage-local failure signal: command selection reports a
// @ref etc::argpcli::selection_stop, option parsing a @ref etc::argpcli::option_error, and
// positional assignment a @ref etc::argpcli::positional_error. This partition unifies
// those into ONE canonical value — @ref etc::argpcli::parse_error — carrying a stable
// category plus enough token and declaration context for a later stage to *name*
// the failure. It is deliberately the error MODEL, not its rendering: turning a
// @ref etc::argpcli::parse_error into human prose is Milestone-5 work (roadmap slug
// `diagnostic-render`), and this partition formats nothing.
//
// The taxonomy follows the tech-spec "Error model": a small value with a stable
// category, the offending token index and borrowed token view when applicable,
// the matched command identifier, and the related option or positional
// declaration identifier. The category set here covers exactly the Milestone-2
// grammar surface — unknown command, unknown long/short option, missing/unexpected
// option value, missing-required/too-many positionals, and bounded-state capacity
// exhaustion. The tech-spec error model also names categories produced by later
// milestones (invalid value, validation failed, counter overflow, duplicate
// option, ambiguous token, group violation); those are deferred to the stages
// that produce them (Milestone-3 conversion/validation and Milestone-4
// constraints/precedence) and will *extend* @ref etc::argpcli::parse_error_category.
// Because the stage adapters switch over the enum with no silently-swallowing
// `default`, adding a category is a compile-time-checked change: every adapter
// that must handle it fails to compile until it does.
//
// Two accepted invariants are load-bearing:
//
//   * ADR 0002 (stack-only runtime): a @ref etc::argpcli::parse_error is a fixed-size
//     aggregate — a category enum, a handful of `std::size_t` indices, a `char`,
//     and a borrowed `std::string_view` that aliases the caller's argv storage.
//     It owns no runtime string and allocates nothing; building one from any
//     stage signal is a pure value computation. Capacity exhaustion is mapped to
//     the @ref etc::argpcli::parse_error_category::capacity_exceeded category, never a
//     growth (tech-spec invariant 5).
//   * Tech-spec invariant 7 (parse failures are values): every adapter returns a
//     @ref etc::argpcli::parse_error by value and throws nothing. A parse either yields
//     results or a @ref etc::argpcli::parse_error; there is no error-signalling throw.
//
// Declaration context. Each category carries the indices a formatter needs and no
// more. Command errors carry the command being selected; option errors carry the
// searched command for an unknown spelling and the *declaring* command/option
// (an inherited ancestor included) for a matched-option failure; positional
// errors carry the selected command and the related slot. Every index is an index
// into the compile-time tree (or @ref etc::argpcli::npos when none applies), never an
// owning name, so the formatter recovers the exact declaration from the frozen
// tree without this value retaining any tree storage.
//
// Seam for `bounded-parse-state` (roadmap slug, task 4918): the single fixed-
// capacity parse-state result holds one @ref etc::argpcli::parse_error (the first
// failure encountered along selection -> options -> positionals). That stage maps
// the option and positional signals with @ref etc::argpcli::to_parse_error and, when it
// classifies a residual token as an unrecognized command (a required subcommand or
// a precedence decision), builds the command error with @ref
// etc::argpcli::unknown_command_error; it stores the first non-`none` result. This
// partition supplies the value type and the mappings, not the orchestration —
// which is why the selection mapping is a named builder rather than a
// `to_parse_error` overload (see @ref etc::argpcli::unknown_command_error).
// ---------------------------------------------------------------------------

namespace etc::argpcli {

/**
 * @brief The stable category of a unified parse failure.
 *
 * The closed set of Milestone-2 grammar failures. @ref none means no failure. The
 * remaining members each correspond to exactly one malformed-input shape a
 * grammar stage detects; a later milestone extends this enum with its own
 * categories (see the partition overview). Stage adapters switch over this enum
 * exhaustively with no `default`, so an added category is caught at compile time.
 */
export enum class parse_error_category {
  none,                        ///< No parse failure occurred.
  unknown_command,             ///< A token in command position named no subcommand.
  unknown_long_option,         ///< A `--name` token matched no declared option.
  unknown_short_option,        ///< A `-s` cluster character matched no declared option.
  missing_option_value,        ///< A value-taking option was supplied no value.
  unexpected_option_value,     ///< A flag option was given an attached `=value`.
  missing_required_positional, ///< A required positional slot received no value.
  too_many_positionals,        ///< More tokens remained than the positionals accept.
  capacity_exceeded,           ///< A bounded occurrence store overflowed its capacity.
  missing_required_option,     ///< A required option was never supplied.
  constraint_violation         ///< A declared constraint group was not satisfied.
};

/**
 * @brief A single, canonical parse failure with token and declaration context.
 *
 * The unified value the three grammar stages map into. It records the stable
 * @ref category_, the offending argv token index and borrowed token view (empty
 * when the failure has no token, such as a missing required positional or
 * option), the matched or searched command index, the related option,
 * positional, and constraint indices, and the offending short-option
 * character. Every declaration reference
 * is an index into the compile-time tree, or @ref npos when that context does not
 * apply to the category; the value owns no runtime storage beyond a borrowed
 * @ref token_ that aliases caller argv storage (tech-spec invariant 4) and is
 * therefore valid only for that storage's lifetime. It performs no dynamic
 * allocation, and constructing one throws nothing. Data members precede the
 * accessors per the project layout convention.
 */
export struct parse_error {
  /** @brief The failure category; @ref parse_error_category::none when no failure occurred. */
  parse_error_category category_{parse_error_category::none};
  /** @brief The argv token index of the offending or missing token. */
  std::size_t token_index_{};
  /** @brief The offending token, borrowed from caller storage; empty when none applies. */
  std::string_view token_{};
  /** @brief Pre-order index of the command the failure concerns, or @ref npos. */
  std::size_t command_index_{npos};
  /** @brief Index of the related option within its declaring command, or @ref npos. */
  std::size_t option_index_{npos};
  /** @brief Index of the related positional within the command, or @ref npos. */
  std::size_t positional_index_{npos};
  /** @brief The offending short-option character, or @ref no_short_name when not applicable. */
  char short_name_{no_short_name};
  /** @brief Index of the violated constraint within the command, or @ref npos. */
  std::size_t constraint_index_{npos};

  /**
   * @brief The failure category.
   * @return The category, or @ref parse_error_category::none.
   */
  [[nodiscard]] constexpr auto category() const -> parse_error_category {
    return category_;
  }

  /**
   * @brief The argv token index of the offending or missing token.
   * @return The zero-based token index.
   */
  [[nodiscard]] constexpr auto token_index() const -> std::size_t {
    return token_index_;
  }

  /**
   * @brief The offending token view.
   * @return The borrowed token that triggered the failure; empty when none applies.
   */
  [[nodiscard]] constexpr auto token() const -> std::string_view {
    return token_;
  }

  /**
   * @brief The command the failure concerns.
   * @return The pre-order command index, or @ref npos when no command context applies.
   */
  [[nodiscard]] constexpr auto command_index() const -> std::size_t {
    return command_index_;
  }

  /**
   * @brief The related option within its declaring command.
   * @return The option index, or @ref npos when no option context applies.
   */
  [[nodiscard]] constexpr auto option_index() const -> std::size_t {
    return option_index_;
  }

  /**
   * @brief The related positional slot within the command.
   * @return The positional index, or @ref npos when no positional context applies.
   */
  [[nodiscard]] constexpr auto positional_index() const -> std::size_t {
    return positional_index_;
  }

  /**
   * @brief The offending short-option character.
   * @return The character for a short-option failure, or @ref no_short_name.
   */
  [[nodiscard]] constexpr auto short_name() const -> char {
    return short_name_;
  }

  /**
   * @brief The violated constraint group within the command.
   * @return The constraint index, or @ref npos when no constraint applies.
   */
  [[nodiscard]] constexpr auto constraint_index() const -> std::size_t {
    return constraint_index_;
  }

  /**
   * @brief Whether this value records a failure.
   * @return True when @ref category_ is not @ref parse_error_category::none.
   */
  [[nodiscard]] constexpr auto failed() const -> bool {
    return category_ != parse_error_category::none;
  }

  /**
   * @brief Compare two parse errors by their contents.
   * @return True when category, token index, token, command, option, positional,
   *         and short-name context all match.
   */
  constexpr auto operator==(parse_error const&) const -> bool = default;
};

/**
 * @brief Build the canonical unknown-command error for an explicit token.
 *
 * The classification seam for a caller that already holds the offending word and
 * its original argument position rather than a cursor resting on it — the shape
 * the permuting walk of @ref parse is in, since it discovers the word partway
 * through the stream and keeps consuming tokens after it. The selection overload
 * delegates here, so both spellings of the decision produce an identical value.
 * Formats nothing; throws nothing.
 *
 * @param command_index Pre-order index of the command whose children were searched.
 * @param token_index Index of the offending token in the original argument list.
 * @param token The offending token, borrowed from caller storage.
 * @return The unknown-command error. Performs no dynamic allocation.
 */
export [[nodiscard]] constexpr auto unknown_command_error(std::size_t command_index,
                                                          std::size_t token_index,
                                                          std::string_view token) -> parse_error {
  return parse_error{.category_ = parse_error_category::unknown_command,
                     .token_index_ = token_index,
                     .token_ = token,
                     .command_index_ = command_index};
}

/**
 * @brief Build the canonical unknown-command error for a selection's residual token.
 *
 * Unlike the option and positional adapters, command selection does not
 * independently produce an error: a @ref selection_stop is a *normal* outcome
 * (the parser partition states both reasons are non-errors), because a residual
 * non-command token is very often a legitimate option or positional the next
 * stage consumes. Deciding that a residual token is instead an unrecognized
 * command — because a subcommand is required, or because grammar precedence
 * (Milestone-4, roadmap slug `grammar-precedence`) assigns the token to command
 * position and no later stage claims it — is the caller's classification, not
 * something the stop reason determines alone. This function is therefore a named
 * builder the caller invokes once it has made that decision, rather than a
 * `to_parse_error` overload that would wrongly flag every residual option token.
 *
 * When selection consumed every token there is no residual to misclassify, so the
 * result is a @ref parse_error_category::none value; otherwise it is a @ref
 * parse_error_category::unknown_command naming the residual token (read from
 * @p cursor, which selection left positioned at it), its index, and the command
 * whose children were searched. Formats nothing; throws nothing.
 *
 * @tparam Capacity Character capacity of the selection's stored path segments.
 * @tparam MaxDepth Maximum representable path depth of the selection.
 * @param selection The command-selection outcome whose residual token is classified.
 * @param cursor The cursor as selection left it, positioned at the residual token
 *        for @ref selection_stop::non_command_token.
 * @return The unknown-command error, or a @ref parse_error_category::none value
 *         when selection was exhausted. Performs no dynamic allocation.
 *
 * @note The permuting walk of @ref parse discovers the offending word partway
 *       through the token stream rather than at the cursor selection stopped on,
 *       so it classifies with the explicit-token overload below; both build the
 *       same value.
 */
export template <std::size_t Capacity, std::size_t MaxDepth>
[[nodiscard]] constexpr auto
unknown_command_error(command_selection<Capacity, MaxDepth> const& selection,
                      argument_cursor const& cursor) -> parse_error {
  switch (selection.stop()) {
  case selection_stop::exhausted:
    return {};
  case selection_stop::non_command_token:
    return unknown_command_error(selection.index(), cursor.index(),
                                 cursor.exhausted() ? std::string_view{} : cursor.peek());
  }
  std::unreachable();
}

/**
 * @brief Map an option-grammar signal to a canonical @ref parse_error.
 *
 * Translates each @ref option_error_kind into its @ref parse_error_category and
 * carries the token context the signal already holds. An unknown long or short
 * option has no owning declaration, so it records @p command_index (the command
 * whose option set, together with its ancestors', was searched) with an @ref npos
 * option; a matched-option failure (missing or unexpected value) records the
 * declaring command and option the signal captured, which may be an inherited
 * ancestor; a capacity overflow concerns the occurrence container rather than one
 * option, so it records @p command_index with an @ref npos option. The switch is
 * exhaustive with no `default`, so a new @ref option_error_kind fails to compile
 * here until it is handled. Formats nothing; throws nothing.
 *
 * @param error The option-grammar signal (a @ref option_error_kind::none value
 *        maps to a @ref parse_error_category::none result).
 * @param command_index Pre-order index of the selected command whose options were
 *        parsed (from @ref command_selection::index).
 * @return The canonical error. Performs no dynamic allocation.
 */
export [[nodiscard]] constexpr auto to_parse_error(option_error const& error,
                                                   std::size_t command_index) -> parse_error {
  switch (error.kind_) {
  case option_error_kind::none:
    return {};
  case option_error_kind::unknown_long_option:
    return parse_error{.category_ = parse_error_category::unknown_long_option,
                       .token_index_ = error.token_index_,
                       .token_ = error.token_,
                       .command_index_ = command_index};
  case option_error_kind::unknown_short_option:
    return parse_error{.category_ = parse_error_category::unknown_short_option,
                       .token_index_ = error.token_index_,
                       .token_ = error.token_,
                       .command_index_ = command_index,
                       .short_name_ = error.short_name_};
  case option_error_kind::missing_value:
    return parse_error{.category_ = parse_error_category::missing_option_value,
                       .token_index_ = error.token_index_,
                       .token_ = error.token_,
                       .command_index_ = error.command_index_,
                       .option_index_ = error.option_index_,
                       .short_name_ = error.short_name_};
  case option_error_kind::unexpected_value:
    return parse_error{.category_ = parse_error_category::unexpected_option_value,
                       .token_index_ = error.token_index_,
                       .token_ = error.token_,
                       .command_index_ = error.command_index_,
                       .option_index_ = error.option_index_,
                       .short_name_ = error.short_name_};
  case option_error_kind::capacity_exceeded:
    return parse_error{.category_ = parse_error_category::capacity_exceeded,
                       .token_index_ = error.token_index_,
                       .token_ = error.token_,
                       .command_index_ = command_index};
  }
  std::unreachable();
}

/**
 * @brief Map a positional-grammar signal to a canonical @ref parse_error.
 *
 * Translates each @ref positional_error_kind into its @ref parse_error_category,
 * carrying the token context the signal holds and recording @p command_index as
 * the command whose positionals were assigned. A missing-required or capacity
 * failure carries the related slot index the signal captured; a too-many failure
 * belongs to no slot and carries @ref npos, matching the signal. The switch is
 * exhaustive with no `default`, so a new @ref positional_error_kind fails to
 * compile here until it is handled. Formats nothing; throws nothing.
 *
 * @param error The positional-grammar signal (a @ref positional_error_kind::none
 *        value maps to a @ref parse_error_category::none result).
 * @param command_index Pre-order index of the selected command whose positionals
 *        were assigned (from @ref command_selection::index).
 * @return The canonical error. Performs no dynamic allocation.
 */
export [[nodiscard]] constexpr auto to_parse_error(positional_error const& error,
                                                   std::size_t command_index) -> parse_error {
  switch (error.kind_) {
  case positional_error_kind::none:
    return {};
  case positional_error_kind::missing_required:
    return parse_error{.category_ = parse_error_category::missing_required_positional,
                       .token_index_ = error.token_index_,
                       .token_ = error.token_,
                       .command_index_ = command_index,
                       .positional_index_ = error.positional_index_};
  case positional_error_kind::too_many:
    return parse_error{.category_ = parse_error_category::too_many_positionals,
                       .token_index_ = error.token_index_,
                       .token_ = error.token_,
                       .command_index_ = command_index,
                       .positional_index_ = error.positional_index_};
  case positional_error_kind::capacity_exceeded:
    return parse_error{.category_ = parse_error_category::capacity_exceeded,
                       .token_index_ = error.token_index_,
                       .token_ = error.token_,
                       .command_index_ = command_index,
                       .positional_index_ = error.positional_index_};
  }
  std::unreachable();
}

} // namespace etc::argpcli
