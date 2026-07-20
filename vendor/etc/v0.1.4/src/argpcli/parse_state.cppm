export module etc.argpcli:parse_state;

import :names;
import :declaration;
import :input;
import :parser;
import :option_grammar;
import :positional_grammar;
import :parse_errors;
import std;

// ---------------------------------------------------------------------------
// Bounded parse state (the Milestone-2 compose)
//
// This partition is the culminating Milestone-2 (allocation-free parser core)
// stage (roadmap slug `bounded-parse-state`). Where the four preceding stages
// each parse one facet of the token stream — command selection (`:parser`),
// option grammar (`:option_grammar`), positional grammar (`:positional_grammar`),
// and the canonical error model (`:parse_errors`) — this partition composes the
// whole walk into ONE fixed-capacity value. @ref etc::argpcli::parse selects the
// command, then drives the option and positional grammars TOGETHER — permuted,
// GNU-style, see below — over a single @ref etc::argpcli::argument_cursor in one
// pass, folding their outcomes into a @ref etc::argpcli::parse_state: the matched
// command node and its canonical path, the raw option and positional occurrences,
// per-declaration presence and bounded counts, and the FIRST canonical
// @ref etc::argpcli::parse_error encountered along the walk.
//
// The result stays deliberately RAW, matching the milestone boundary: it records
// which options and positionals were present, how many times, and their borrowed
// value views, but it converts nothing to a typed result, applies no set/append/
// count action, enforces no constraint or validator, and formats no diagnostic.
// Typed conversion, action semantics, and dispatch are Milestone-3 work; the
// presence and raw-value surface here is exactly what that stage needs to apply
// defaults, required-checks, and actions.
//
// Two accepted invariants are load-bearing, and this partition is where they
// become a property of the WHOLE parse rather than of one stage:
//
//   * ADR 0002 (stack-only runtime): the entire @ref etc::argpcli::parse_state and the
//     @ref etc::argpcli::parse pass are fixed-capacity. Every sub-result the state owns
//     (@ref etc::argpcli::command_selection, @ref etc::argpcli::option_parse,
//     @ref etc::argpcli::positional_parse, @ref etc::argpcli::parse_error) is itself a
//     fixed-size aggregate of caller-templated capacity, so the composed value
//     allocates nothing and grows nothing; overflow anywhere in the walk becomes a
//     @ref etc::argpcli::parse_error_category::capacity_exceeded value, never a growth
//     (tech-spec invariant 5). Presence and counts are read from the bounded
//     occurrence stores, so they add no storage and cannot exceed the store bound.
//   * Tech-spec invariant 7 (parse failures are values): @ref etc::argpcli::parse
//     returns a @ref etc::argpcli::parse_state by value and throws nothing; a malformed
//     input yields a state whose @ref etc::argpcli::parse_state::error is a non-`none`
//     @ref etc::argpcli::parse_error, not an exception.
//
// Capacity contract (Q804 two tiers). The state is dimensioned by four bounds:
// the selection path's segment @p Capacity and @p MaxDepth, the option store's
// @p MaxOptionOccurrences, and the positional store's @p MaxPositionalOccurrences.
// The simple tier takes every bound from its default (the same defaults the
// per-stage partitions publish), so `parse<Tree>(cursor)` needs no capacity
// argument. The advanced tier supplies the bounds explicitly — for example
// `parse<Tree, MaxDepth, 64, 16>(cursor)` — exactly as the declaration side takes
// an explicit `capacities` profile. The path segment capacity is derived from the
// tree's own command-name text width, and `MaxDepth` defaults to the tree's own
// deepest command path (never below the simple-tier depth), so neither needs
// stating and a default-tier parse can never silently truncate a canonical path;
// an explicit `MaxDepth` below the tree's depth is a compile error, not a
// truncation. Every bound is a hard fixed capacity: exceeding a store is a
// `capacity_exceeded` error the compose surfaces as the first error, never a
// reallocation.
//
// Permutation (GNU-style), and where options may appear. Options, subcommands,
// and positionals are NOT three consecutive spans of the token stream: a user
// may write `tool show RUN-ID --config-dir X`, `tool show --config-dir X RUN-ID`,
// or `tool --config-dir X show RUN-ID`, and all three must mean the same thing.
// The compose therefore drives ONE walk that does command selection, option
// recognition, and positional assignment together. Each token is classified
// once, in order:
//
//   * `--` terminates option recognition. Everything after it is positional or
//     passthrough VERBATIM — an option-shaped token there is an ordinary value,
//     never re-recognized.
//   * A token that begins with `-` and is neither exactly `--` nor a lone `-`
//     is an option, taking its value token where the declaration calls for one.
//     It resolves against the command reached SO FAR and that command's
//     ancestors — which is precisely what scopes the two positions: before a
//     subcommand only its ancestors' options are in scope (the "global" or
//     "persistent" flags of the Cobra/kubectl model), and after it the
//     subcommand's own options join them. A `-`-led token matching no
//     declaration stays an unknown-option error; it never falls through to
//     positional assignment and never swallows the following token as a guessed
//     value, because a mistyped option silently becoming an operand — or eating
//     the subcommand name — is exactly the failure mode this grammar exists to
//     prevent.
//   * A plain word descends into a subcommand while selection is still open,
//     which it is until the first word that names no child. That word, and every
//     plain word after it, fills the declared positionals left-to-right in the
//     order written. Command selection therefore remains a leading run of words
//     and an operand can never be re-read as a command, no matter what it spells.
//
// The walk stays single-pass and allocation-free: the option side reuses the
// one @ref etc::argpcli::detail::walk_option_tokens grammar, and the positional side
// is a @ref etc::argpcli::detail::positional_assigner fed one token at a time as the
// walk discovers them, so no token is buffered, re-scanned, or permuted in
// storage. Every recorded index — occurrence token indices and error token
// indices alike — refers to the token's ORIGINAL argument position, so a
// diagnostic points at what the user actually typed.
//
// Error precedence (which failure is "first"). The walk is linear over one
// cursor, so the token stream itself orders the failures, and the compose
// records the first:
//
//   1. Option-grammar error. An option failure stops the walk at the offending
//      token, so nothing the positional side records afterwards can precede it.
//   2. Unknown command. When the walk found no option error but a plain
//      (non-option) word reached a command that has subcommands and declares no
//      positional to absorb it, that word sits in COMMAND position and names no
//      subcommand, mapped through @ref etc::argpcli::unknown_command_error. A word
//      a positional does consume is a normal token, not a command miss; the
//      command-versus-positional precedence for a command that declares BOTH
//      children and positionals is a Milestone-4 concern (roadmap slug
//      `grammar-precedence`), and until then a declared positional consumes it.
//      A word after a `--` terminator is passthrough and never a command miss.
//   3. Positional-grammar error. Otherwise the positional side's first error
//      (missing-required, too-many, or capacity) is mapped.
//
// The occurrence stores are always populated (the tail is drained even when an
// earlier error is already recorded), so a @ref etc::argpcli::parse_state carries the
// raw occurrences it did parse regardless of where the walk failed; only the
// single retained @ref etc::argpcli::parse_error reflects the precedence above.
//
// The stage-local @ref etc::argpcli::select_command, @ref etc::argpcli::parse_options, and
// @ref etc::argpcli::parse_positionals remain exported and unchanged for callers that
// drive the grammars themselves: selection there stops at the first non-command
// token (it does not skip options) and option parsing stops at the first
// positional. They are the staged spelling; the composed @ref etc::argpcli::parse is
// the user-facing one, and @ref etc::argpcli::complete resolves its command path with
// this same walk so completion cannot suggest what parsing would reject.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

namespace detail {

// The concrete command-node type carried by a declaration tree threaded as a
// non-type template parameter, mirroring the `:parser` derivation so the compose
// sizes its selection path from the tree's own text capacity without a separate
// template argument.
template <auto Tree>
using state_node = typename std::remove_cvref_t<decltype(Tree.nodes_)>::value_type;

// The text capacity of a tree's command names, used as the selection path segment
// capacity of the composed @ref parse_state.
template <auto Tree>
inline constexpr std::size_t state_capacity = node_name_capacity<state_node<Tree>>;

// Whether the command at @p command_index declares at least one direct
// subcommand. A plain residual word at a command that has children but no
// positional to absorb it is an unrecognized subcommand rather than a positional.
template <auto Tree>
[[nodiscard]] constexpr auto command_has_children(std::size_t command_index) -> bool {
  for (std::size_t index = 0; index < Tree.size(); ++index) {
    if (Tree.nodes_[index].parent_ == command_index) {
      return true;
    }
  }
  return false;
}

// The number of positionals the command at @p command_index declares locally, or
// zero for an out-of-range index. Positionals are never inherited.
template <auto Tree>
[[nodiscard]] constexpr auto command_positional_count(std::size_t command_index) -> std::size_t {
  if (command_index >= Tree.size()) {
    return 0;
  }
  return Tree.nodes_[command_index].positional_count_;
}

// Whether a token is option-shaped: at least two characters beginning with '-'.
// Mirrors the option stage's candidate rule so the compose classifies a residual
// the same way the option stage would have. "-" alone is a positional.
[[nodiscard]] constexpr auto is_option_shaped(std::string_view token) -> bool {
  return token.size() >= 2 && token.front() == '-';
}

} // namespace detail

/**
 * @brief Contract for an injectable environment lookup.
 *
 * Mirrors `etc::config`'s environment-lookup seam in allocation-free form: the
 * callable maps a variable name to its value, or `std::nullopt` when the
 * variable is unset. Production parses use @ref process_environment (the
 * default), which reads the real process environment; tests inject a fake.
 * A returned view must outlive the parse state that stores it — the process
 * environment satisfies this, and a test fake returns views of storage it
 * keeps alive.
 *
 * @tparam Lookup Immutable callable queried once per candidate variable.
 */
export template <typename Lookup>
concept environment_lookup =
    std::invocable<Lookup const&, std::string_view> &&
    std::convertible_to<std::invoke_result_t<Lookup const&, std::string_view>,
                        std::optional<std::string_view>>;

/**
 * @brief The default environment lookup: the real process environment.
 *
 * Reads `std::getenv` at runtime; during constant evaluation there is no
 * process environment, so every lookup reports the variable unset and a
 * `constexpr` parse simply sees no fallback. Allocation-free: the
 * NUL-terminated name is staged in a fixed stack buffer (a name longer than
 * the buffer reports unset — declaration names are bounded far below it).
 */
export struct process_environment {
  /**
   * @brief Look one variable up in the process environment.
   * @param name The variable name, e.g. `TOOL_LEVEL`.
   * @return The variable's value, or `std::nullopt` when unset (always, in
   *         constant evaluation).
   */
  [[nodiscard]] constexpr auto operator()(std::string_view name) const
      -> std::optional<std::string_view> {
    if consteval {
      return std::nullopt;
    }
    std::array<char, 256> buffer{};
    if (name.size() >= buffer.size()) {
      return std::nullopt;
    }
    std::ranges::copy(name, buffer.begin());
    char const* const value = std::getenv(buffer.data());
    if (value == nullptr) {
      return std::nullopt;
    }
    return std::string_view{value};
  }
};

/**
 * @brief The whole outcome of parsing a token stream against a declaration tree.
 *
 * A single fixed-capacity value composing the three grammar stages: the matched
 * command (@ref command_selection, with its canonical alias-invariant path), the
 * raw option occurrences (@ref option_parse), the raw positional occurrences
 * (@ref positional_parse), and the first canonical failure (@ref parse_error,
 * category @ref parse_error_category::none on success). It owns no runtime storage
 * beyond the fixed-capacity sub-results and the borrowed value views inside their
 * occurrences, which alias the caller's argv storage (tech-spec invariant 4) and
 * are valid only for that storage's lifetime. Presence and counts are read from
 * the bounded occurrence stores, so the value neither allocates nor grows.
 *
 * The state is deliberately raw: it records which options and positionals were
 * present, how many times, and their borrowed values, but performs no typed
 * conversion, action application, constraint enforcement, or rendering — those are
 * later-milestone concerns that consume this presence-and-values surface. Data
 * members precede the accessors per the project layout convention.
 *
 * @tparam Capacity Character capacity of each stored selection path segment.
 * @tparam MaxDepth Maximum representable selection path depth.
 * @tparam MaxOptionOccurrences Fixed capacity of the option occurrence store.
 * @tparam MaxPositionalOccurrences Fixed capacity of the positional occurrence store.
 */
export template <std::size_t Capacity = default_name_capacity,
                 std::size_t MaxDepth = default_path_depth,
                 std::size_t MaxOptionOccurrences = default_max_occurrences,
                 std::size_t MaxPositionalOccurrences = default_max_positional_occurrences>
struct parse_state {
  /** @brief The matched command, its depth, stop reason, and canonical path. */
  command_selection<Capacity, MaxDepth> selection_{};
  /** @brief The raw option occurrences, first option error, and terminator state. */
  option_parse<MaxOptionOccurrences> options_{};
  /** @brief The raw positional occurrences and first positional error. */
  positional_parse<MaxPositionalOccurrences> positionals_{};
  /** @brief The first canonical failure along the walk; @ref parse_error_category::none on success. */
  parse_error error_{};
  /** @brief Whether an undeclared `--help`/`-h` was recognized as a help request. */
  bool help_{};

  /**
   * @brief The matched command selection.
   * @return The selection outcome, including the canonical path and stop reason.
   */
  [[nodiscard]] constexpr auto selection() const -> command_selection<Capacity, MaxDepth> const& {
    return selection_;
  }

  /**
   * @brief The pre-order index of the matched command.
   * @return The command index, or @ref npos when the tree held no commands.
   */
  [[nodiscard]] constexpr auto command_index() const -> std::size_t {
    return selection_.index();
  }

  /**
   * @brief The matched command's canonical, root-first path.
   * @return The alias-invariant path of the selected command.
   */
  [[nodiscard]] constexpr auto path() const -> command_path<Capacity, MaxDepth> const& {
    return selection_.path();
  }

  /**
   * @brief The recorded option occurrences and option-stage state.
   * @return The option parse: raw occurrences, first option error, and `--` state.
   */
  [[nodiscard]] constexpr auto options() const -> option_parse<MaxOptionOccurrences> const& {
    return options_;
  }

  /**
   * @brief The recorded positional occurrences and positional-stage state.
   * @return The positional parse: raw occurrences and first positional error.
   */
  [[nodiscard]] constexpr auto positionals() const
      -> positional_parse<MaxPositionalOccurrences> const& {
    return positionals_;
  }

  /**
   * @brief Whether a bare `--` terminated option recognition.
   * @return True when the option stage consumed a `--` terminator.
   */
  [[nodiscard]] constexpr auto terminated() const -> bool {
    return options_.terminated();
  }

  /**
   * @brief The first canonical failure encountered along the walk.
   * @return The parse error; @ref parse_error_category::none when parsing succeeded.
   */
  [[nodiscard]] constexpr auto error() const -> parse_error const& {
    return error_;
  }

  /**
   * @brief Whether the parse recorded a failure.
   * @return True when @ref error carries a category other than
   *         @ref parse_error_category::none.
   */
  [[nodiscard]] constexpr auto failed() const -> bool {
    return error_.failed();
  }

  /**
   * @brief Whether the input asked for help.
   *
   * True when an undeclared `--help` token or `-h` short character was
   * recognized as the conventional help request. A tree that declares either
   * spelling itself always wins: the option parses normally and this stays
   * false. A help request is not a failure and suppresses declaration-level
   * enforcement — `tool run --help` shows help even with required options
   * missing.
   *
   * @return True when help was requested for the matched command.
   */
  [[nodiscard]] constexpr auto help_requested() const -> bool {
    return help_;
  }

  /**
   * @brief How many times an option was present, keyed by its declaration.
   *
   * Counts the recorded occurrences whose declaring command and option index match
   * (@p command_index, @p option_index) — the same pair @ref option_occurrence
   * carries, so an inherited option is queried by its ancestor's index just as it
   * was recorded. The count is bounded by the option store capacity; scanning the
   * store allocates nothing.
   *
   * @param command_index Pre-order index of the command declaring the option (the
   *        matched command for a local option, an ancestor for an inherited one).
   * @param option_index Index of the option within that command's local options.
   * @return The number of matching recorded occurrences.
   */
  [[nodiscard]] constexpr auto option_count(std::size_t command_index,
                                            std::size_t option_index) const -> std::size_t {
    std::size_t total = 0;
    for (std::size_t index = 0; index < options_.size(); ++index) {
      auto const& occurrence = options_[index];
      if (occurrence.command_index() == command_index &&
          occurrence.option_index() == option_index) {
        ++total;
      }
    }
    return total;
  }

  /**
   * @brief Whether an option was present at least once.
   * @param command_index Pre-order index of the declaring command.
   * @param option_index Index of the option within that command's local options.
   * @return True when @ref option_count is non-zero.
   */
  [[nodiscard]] constexpr auto option_present(std::size_t command_index,
                                              std::size_t option_index) const -> bool {
    return option_count(command_index, option_index) != 0;
  }

  /**
   * @brief The raw borrowed value of one option occurrence.
   *
   * Returns the value view of the @p occurrence-th (zero-based) recorded
   * occurrence of the option declared at (@p command_index, @p option_index), in
   * the order the tokens appeared. A flag occurrence and an empty `--name=` value
   * both yield an empty view; use @ref option_present or the occurrence's
   * @ref option_occurrence::has_value to distinguish them. An out-of-range
   * @p occurrence yields an empty view.
   *
   * @param command_index Pre-order index of the declaring command.
   * @param option_index Index of the option within that command's local options.
   * @param occurrence Zero-based occurrence ordinal among matching occurrences.
   * @return The borrowed value view, or an empty view when none applies.
   */
  [[nodiscard]] constexpr auto option_value(std::size_t command_index, std::size_t option_index,
                                            std::size_t occurrence = 0) const -> std::string_view {
    std::size_t seen = 0;
    for (std::size_t index = 0; index < options_.size(); ++index) {
      auto const& recorded = options_[index];
      if (recorded.command_index() == command_index && recorded.option_index() == option_index) {
        if (seen == occurrence) {
          return recorded.value();
        }
        ++seen;
      }
    }
    return {};
  }

  /**
   * @brief How many tokens filled a positional slot.
   *
   * Counts the recorded occurrences assigned to the local positional at
   * @p positional_index; a variadic tail slot yields its absorbed-token count. The
   * count is bounded by the positional store capacity; scanning allocates nothing.
   *
   * @param positional_index Index of the positional within the matched command's
   *        local positionals.
   * @return The number of tokens assigned to the slot.
   */
  [[nodiscard]] constexpr auto positional_count(std::size_t positional_index) const -> std::size_t {
    std::size_t total = 0;
    for (std::size_t index = 0; index < positionals_.size(); ++index) {
      if (positionals_[index].positional_index() == positional_index) {
        ++total;
      }
    }
    return total;
  }

  /**
   * @brief Whether a positional slot received at least one token.
   * @param positional_index Index of the positional within the matched command.
   * @return True when @ref positional_count is non-zero.
   */
  [[nodiscard]] constexpr auto positional_present(std::size_t positional_index) const -> bool {
    return positional_count(positional_index) != 0;
  }

  /**
   * @brief The raw borrowed value of one positional occurrence.
   *
   * Returns the value view of the @p occurrence-th (zero-based) token assigned to
   * the positional at @p positional_index, in token order. An out-of-range
   * @p occurrence yields an empty view.
   *
   * @param positional_index Index of the positional within the matched command.
   * @param occurrence Zero-based ordinal among tokens assigned to the slot.
   * @return The borrowed value view, or an empty view when none applies.
   */
  [[nodiscard]] constexpr auto positional_value(std::size_t positional_index,
                                                std::size_t occurrence = 0) const
      -> std::string_view {
    std::size_t seen = 0;
    for (std::size_t index = 0; index < positionals_.size(); ++index) {
      auto const& recorded = positionals_[index];
      if (recorded.positional_index() == positional_index) {
        if (seen == occurrence) {
          return recorded.value();
        }
        ++seen;
      }
    }
    return {};
  }

  /**
   * @brief Compare two parse states by their contents.
   * @return True when selection, option parse, positional parse, and error match.
   */
  constexpr auto operator==(parse_state const&) const -> bool = default;
};

namespace detail {

// Enforce declared requiredness and constraint groups against the recorded
// occurrences, once the token walk itself succeeded. Requiredness applies to
// every option reachable at the matched command (local and inherited, walked
// root-first in declaration order); constraint groups apply on every command
// along the selection path against that command's own options, the same scope
// their member references resolve in. The first violation wins; its
// token_index_ is the end-of-input index, since the failure is an absence.
template <auto Tree, typename State>
constexpr auto enforce_declarations(State const& state, std::size_t end_index) -> parse_error {
  std::size_t const selected = state.command_index();
  if (selected >= Tree.size()) {
    return {};
  }

  std::array<std::size_t, Tree.size()> chain{};
  std::size_t depth = 0;
  for (std::size_t node = selected; node != npos; node = Tree.nodes_[node].parent_) {
    chain[depth++] = node;
  }

  for (std::size_t step = depth; step != 0; --step) {
    std::size_t const command = chain[step - 1];
    auto const& declared = Tree.nodes_[command];
    for (std::size_t option = 0; option < declared.option_count_; ++option) {
      if (declared.options_[option].required_ && !state.option_present(command, option)) {
        return parse_error{.category_ = parse_error_category::missing_required_option,
                           .token_index_ = end_index,
                           .command_index_ = command,
                           .option_index_ = option};
      }
    }
  }

  for (std::size_t step = depth; step != 0; --step) {
    std::size_t const command = chain[step - 1];
    auto const& declared = Tree.nodes_[command];
    for (std::size_t group = 0; group < declared.constraint_count_; ++group) {
      auto const& constraint = declared.constraints_[group];
      std::size_t present = 0;
      for (std::size_t member = 0; member < constraint.members_.size(); ++member) {
        for (std::size_t option = 0; option < declared.option_count_; ++option) {
          if (declared.options_[option].long_name_ == constraint.members_[member]) {
            if (state.option_present(command, option)) {
              ++present;
            }
            break;
          }
        }
      }
      bool violated = false;
      switch (constraint.kind_) {
      case constraint_kind::mutual_exclusion:
        violated = present > 1;
        break;
      case constraint_kind::at_least_one:
        violated = present == 0;
        break;
      case constraint_kind::exactly_one:
        violated = present != 1;
        break;
      }
      if (violated) {
        return parse_error{.category_ = parse_error_category::constraint_violation,
                           .token_index_ = end_index,
                           .command_index_ = command,
                           .constraint_index_ = group};
      }
    }
  }
  return {};
}

// Synthesize occurrences from the environment, once the token walk itself
// succeeded: every option reachable at the matched command (local and
// inherited, walked root-first like requiredness) that declares an
// environment name and recorded zero occurrences is looked up, and a set
// variable becomes one occurrence appended to the bounded store. Running
// before enforcement and before defaults are applied gives the declared
// precedence flag > environment > default. The synthesized occurrence's
// token_index_ is the end-of-input index (it corresponds to no argv token)
// and its value borrows the lookup's storage. A full occurrence store is a
// capacity_exceeded value, never a growth.
template <auto Tree, typename State, typename Lookup>
constexpr auto apply_environment_fallback(State& state, std::size_t end_index,
                                          Lookup const& lookup) -> parse_error {
  std::size_t const selected = state.command_index();
  if (selected >= Tree.size()) {
    return {};
  }

  std::array<std::size_t, Tree.size()> chain{};
  std::size_t depth = 0;
  for (std::size_t node = selected; node != npos; node = Tree.nodes_[node].parent_) {
    chain[depth++] = node;
  }

  for (std::size_t step = depth; step != 0; --step) {
    std::size_t const command = chain[step - 1];
    auto const& declared = Tree.nodes_[command];
    for (std::size_t option = 0; option < declared.option_count_; ++option) {
      auto const& node = declared.options_[option];
      if (node.environment_name_.empty() || state.option_present(command, option)) {
        continue;
      }
      std::optional<std::string_view> const text = lookup(node.environment_name_.view());
      if (!text) {
        continue;
      }
      auto& store = state.options_;
      if (store.count_ >= store.occurrences_.size()) {
        return parse_error{.category_ = parse_error_category::capacity_exceeded,
                           .token_index_ = end_index,
                           .command_index_ = command,
                           .option_index_ = option};
      }
      bool const takes_value = option_takes_value(node.action_);
      store.occurrences_[store.count_] =
          option_occurrence{.command_index_ = command,
                            .option_index_ = option,
                            .token_index_ = end_index,
                            .value_ = takes_value ? *text : std::string_view{},
                            .has_value_ = takes_value};
      ++store.count_;
    }
  }
  return {};
}

} // namespace detail

/**
 * @brief Parse a token stream against a declaration tree into one bounded state.
 *
 * Drives the whole Milestone-2 walk over a single @p cursor: it selects the
 * matched command (@ref select_command), parses that command's options together
 * with its inherited ancestor options (@ref parse_options), then assigns the
 * remaining tokens to the command's positionals (@ref parse_positionals). The
 * three outcomes are folded into a @ref parse_state whose retained
 * @ref parse_error is the FIRST failure in stream order — an option error, then an
 * unknown command in command position, then a positional error (see the partition
 * overview for the exact precedence and the command-versus-positional rule). The
 * occurrence stores are populated regardless of where the walk failed. When the
 * token walk succeeds, the environment fallback runs next: an option (local or
 * inherited) with zero occurrences whose declared environment variable is set
 * through @p lookup synthesizes one occurrence from the variable's value, so a
 * flag beats the environment and the environment beats the declared default.
 * Declaration-level enforcement runs last: a missing required option (local or
 * inherited, and satisfiable through the environment) or a violated constraint
 * group is reported with its declaring command and slot indices.
 *
 * On return the cursor rests where the last stage left it. The parse allocates
 * nothing and throws nothing; a malformed input is reported through the state's
 * @ref parse_state::error, never an exception.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter (ADR 0005); its commands, options, and positionals are matched.
 * @tparam MaxDepth Maximum representable selection path depth. Defaults to the
 *         larger of the simple-tier depth and @p Tree's own deepest command path,
 *         so a default caller can never under-size the canonical path; an explicit
 *         value smaller than that depth is rejected by a `static_assert` in
 *         @ref select_command rather than truncating the path silently.
 * @tparam MaxOptionOccurrences Fixed capacity of the option occurrence store.
 * @tparam MaxPositionalOccurrences Fixed capacity of the positional occurrence store.
 * @tparam Lookup Environment lookup type; see @ref environment_lookup.
 * @param cursor The token cursor; consumed across all three stages and left at the
 *        first unconsumed token.
 * @param lookup The environment accessor consulted by the fallback; a
 *        synthesized occurrence's value borrows the lookup's storage.
 * @return The composed bounded parse state. Performs no dynamic allocation.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>,
                 std::size_t MaxOptionOccurrences = default_max_occurrences,
                 std::size_t MaxPositionalOccurrences = default_max_positional_occurrences,
                 environment_lookup Lookup>
[[nodiscard]] constexpr auto parse(argument_cursor& cursor, Lookup const& lookup)
    -> parse_state<detail::state_capacity<Tree>, MaxDepth, MaxOptionOccurrences,
                   MaxPositionalOccurrences> {
  parse_state<detail::state_capacity<Tree>, MaxDepth, MaxOptionOccurrences,
              MaxPositionalOccurrences>
      result{};

  static_assert(MaxDepth >= detail::tree_path_depth<Tree>(),
                "argpcli parse: MaxDepth is smaller than the tree's deepest command "
                "path; the canonical path would silently truncate. Increase MaxDepth (its "
                "default already sizes itself from the tree).");

  // ONE walk does command selection, option recognition, and positional
  // assignment together. Each plain word either descends into a subcommand (while
  // selection is still open) or fills a positional slot; each option token is
  // resolved against the command reached SO FAR, which is what scopes an option
  // written before a subcommand to that subcommand's ancestors. Selection closes
  // permanently at the first word that names no child, so the command path stays
  // a leading run of words and a later operand can never be mistaken for a
  // command. The first such word is remembered because, at a command that has
  // subcommands but declares no positional, it is an unrecognized *subcommand*
  // rather than a surplus positional.
  std::size_t current = Tree.size() == 0 ? npos : 0;
  std::size_t depth = 0;
  bool selecting = true;
  std::size_t residual_index = npos;
  std::string_view residual_token{};
  detail::positional_assigner<Tree, MaxPositionalOccurrences> assigner{};

  auto const options = detail::walk_option_tokens<Tree, MaxOptionOccurrences>(
      current, cursor, [&](std::size_t token_index, std::string_view token) {
        if (selecting) {
          if (auto const child = detail::matching_child<Tree>(current, token); child != npos) {
            current = child;
            ++depth;
            return true;
          }
          selecting = false;
        }
        if (residual_index == npos) {
          residual_index = token_index;
          residual_token = token;
        }
        return assigner.accept(current, token_index, token);
      });
  result.options_ = options;

  // Whatever the walk left — the post-`--` passthrough tail, or the remainder
  // after an error stopped it — is positional verbatim, so the state carries the
  // raw occurrences it did parse regardless of where the walk failed. Tokens
  // here never select a command and never set the residual: after a terminator a
  // plain word is passthrough, not a command miss.
  while (!cursor.exhausted()) {
    if (!assigner.accept(current, cursor.index(), cursor.peek())) {
      break;
    }
    (void)cursor.advance();
  }
  assigner.finish(current, cursor.index());
  auto const& positionals = assigner.result();
  result.positionals_ = positionals;

  std::size_t const command_index = current;

  // Rebuild the selection the walk performed. `exhausted` keeps its meaning:
  // every token was consumed as a command name. Anything else — an option, a
  // terminator, or a word that named no child — is a non-command token.
  bool const only_commands = residual_index == npos && options.empty() &&
                             !options.has_error() && !options.terminated();
  result.selection_ = command_selection<detail::state_capacity<Tree>, MaxDepth>{
      .index_ = command_index,
      .depth_ = depth,
      .stop_ = only_commands ? selection_stop::exhausted : selection_stop::non_command_token,
      .path_ = detail::canonical_path<Tree, MaxDepth>(command_index)};

  parse_error error{};
  if (options.has_error()) {
    // An option error stopped the walk at the offending token, so nothing the
    // positional side later recorded can precede it in stream order.
    error = to_parse_error(options.error(), command_index);
  } else if (residual_index != npos && detail::command_has_children<Tree>(command_index) &&
             detail::command_positional_count<Tree>(command_index) == 0) {
    // A plain word reached a command that has subcommands but no positional to
    // absorb it: it sits in command position and names no subcommand.
    error = unknown_command_error(command_index, residual_index, residual_token);
  } else if (positionals.has_error()) {
    error = to_parse_error(positionals.error(), command_index);
  }

  // An undeclared `--help`/`-h` is the conventional help request, not a
  // failure. Declared spellings never reach here (they parse normally), and a
  // help request suppresses enforcement: help must render even when required
  // options are absent.
  if ((error.category() == parse_error_category::unknown_long_option &&
       error.token().starts_with("--help") &&
       (error.token().size() == 6 || error.token()[6] == '=')) ||
      (error.category() == parse_error_category::unknown_short_option &&
       error.short_name() == 'h')) {
    result.help_ = true;
    error = {};
  }

  // The environment fallback runs only over a clean token walk and before
  // enforcement, so a set variable can satisfy a required option and a typed
  // flag always wins over the environment. A help request suppresses it along
  // with enforcement — help must render without consulting the environment.
  if (!error.failed() && !result.help_) {
    error = detail::apply_environment_fallback<Tree>(result, cursor.index(), lookup);
  }

  // Declaration-level enforcement runs last, only over a clean token walk:
  // required options and constraint groups are judged against the recorded
  // occurrences (environment-synthesized ones included), so a stream-order
  // failure keeps precedence.
  if (!error.failed() && !result.help_) {
    error = detail::enforce_declarations<Tree>(result, cursor.index());
  }

  result.error_ = error;
  return result;
}

/**
 * @brief Parse a token stream with the process environment as the fallback.
 *
 * The default-lookup overload of @ref parse: identical semantics with
 * @ref process_environment supplying the environment, so declared
 * @ref option_node::environment_name_ variables are read from the real process
 * environment at runtime (and are simply unset during constant evaluation).
 * Existing callers without environment declarations are unaffected.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter (ADR 0005).
 * @tparam MaxDepth Maximum representable selection path depth; defaults from
 *         @p Tree's own depth.
 * @tparam MaxOptionOccurrences Fixed capacity of the option occurrence store.
 * @tparam MaxPositionalOccurrences Fixed capacity of the positional occurrence store.
 * @param cursor The token cursor; consumed across all stages and left at the
 *        first unconsumed token.
 * @return The composed bounded parse state. Performs no dynamic allocation.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>,
                 std::size_t MaxOptionOccurrences = default_max_occurrences,
                 std::size_t MaxPositionalOccurrences = default_max_positional_occurrences>
[[nodiscard]] constexpr auto parse(argument_cursor& cursor)
    -> parse_state<detail::state_capacity<Tree>, MaxDepth, MaxOptionOccurrences,
                   MaxPositionalOccurrences> {
  return parse<Tree, MaxDepth, MaxOptionOccurrences, MaxPositionalOccurrences>(
      cursor, process_environment{});
}

/**
 * @brief Parse borrowed arguments against a declaration tree into one bounded state.
 *
 * A convenience entry point that builds an @ref argument_cursor over @p arguments
 * and forwards to the cursor overload of @ref parse. The returned
 * @ref parse_state borrows the value views inside @p arguments (tech-spec
 * invariant 4), so it is valid only for that storage's lifetime; the transient
 * cursor is not retained.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter (ADR 0005).
 * @tparam MaxDepth Maximum representable selection path depth; defaults from
 *         @p Tree's own depth so a default caller cannot under-size the path.
 * @tparam MaxOptionOccurrences Fixed capacity of the option occurrence store.
 * @tparam MaxPositionalOccurrences Fixed capacity of the positional occurrence store.
 * @param arguments The borrowed argument tokens; caller-owned for the state's
 *        lifetime.
 * @return The composed bounded parse state. Performs no dynamic allocation.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>,
                 std::size_t MaxOptionOccurrences = default_max_occurrences,
                 std::size_t MaxPositionalOccurrences = default_max_positional_occurrences>
[[nodiscard]] constexpr auto parse(borrowed_arguments const& arguments)
    -> parse_state<detail::state_capacity<Tree>, MaxDepth, MaxOptionOccurrences,
                   MaxPositionalOccurrences> {
  argument_cursor cursor{arguments};
  return parse<Tree, MaxDepth, MaxOptionOccurrences, MaxPositionalOccurrences>(cursor);
}

/**
 * @brief Parse borrowed arguments with an injected environment lookup.
 *
 * The test-and-embedding seam of the environment fallback: identical to the
 * default overload except that declared environment variables are resolved
 * through @p lookup instead of the process environment.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter (ADR 0005).
 * @tparam MaxDepth Maximum representable selection path depth; defaults from
 *         @p Tree's own depth.
 * @tparam MaxOptionOccurrences Fixed capacity of the option occurrence store.
 * @tparam MaxPositionalOccurrences Fixed capacity of the positional occurrence store.
 * @tparam Lookup Environment lookup type; see @ref environment_lookup.
 * @param arguments The borrowed argument tokens; caller-owned for the state's
 *        lifetime.
 * @param lookup The environment accessor consulted by the fallback; a
 *        synthesized occurrence's value borrows the lookup's storage.
 * @return The composed bounded parse state. Performs no dynamic allocation.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>,
                 std::size_t MaxOptionOccurrences = default_max_occurrences,
                 std::size_t MaxPositionalOccurrences = default_max_positional_occurrences,
                 environment_lookup Lookup>
[[nodiscard]] constexpr auto parse(borrowed_arguments const& arguments, Lookup const& lookup)
    -> parse_state<detail::state_capacity<Tree>, MaxDepth, MaxOptionOccurrences,
                   MaxPositionalOccurrences> {
  argument_cursor cursor{arguments};
  return parse<Tree, MaxDepth, MaxOptionOccurrences, MaxPositionalOccurrences>(cursor, lookup);
}

} // namespace etc::argpcli
