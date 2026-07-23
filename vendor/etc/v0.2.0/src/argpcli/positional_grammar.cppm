export module etc.argpcli:positional_grammar;

import :names;
import :declaration;
import :input;
import std;

// ---------------------------------------------------------------------------
// Positional token grammar
//
// This partition is the fourth Milestone-2 (allocation-free parser core) stage.
// It assigns tokens to the selected command's declared positionals in declaration
// order, per product-spec "Positional arguments with required, optional, and
// bounded repeated forms" and tech-spec "Runtime parser / State machine" (the
// positional cursor).
//
// The assignment rule lives in @ref etc::argpcli::detail::positional_assigner, which
// takes tokens ONE AT A TIME, and two callers drive it:
//
//   * @ref etc::argpcli::parse_positionals — the stage-local entry point, driving the
//     assigner from a cursor. It runs after option parsing (`:option_grammar`)
//     left the cursor at the first positional token, or at the first token of a
//     post-`--` passthrough tail, and drains everything remaining into slots.
//   * The composed @ref etc::argpcli::parse — which interleaves option recognition
//     with positional assignment (GNU-style permutation), feeding the assigner
//     each non-option token as its permuting walk discovers it, so an option
//     written AFTER a positional is still an option.
//
// Both share the single assigner, so the staged and permuted walks fill slots
// identically and cannot drift apart.
//
// The stage is deliberately *grammar only*, mirroring the option stage. It emits a
// bounded sequence of structured occurrences — which declared positional slot a
// token filled, and the raw borrowed value view — and a first structured error for
// the later parse-error stage (roadmap slug `parse-errors`) to classify and
// format. It does not convert values to typed results, enforce constraints or
// validators, or render anything; those are Milestone-3/4 concerns. Every stored
// value is a `std::string_view` aliasing the caller's argv storage.
//
// Two accepted invariants are load-bearing:
//
//   * ADR 0002 (stack-only runtime): assignment performs no dynamic allocation.
//     The occurrence sequence lives in a caller-templated, fixed-capacity
//     @ref etc::argpcli::positional_parse array; occurrence overflow is a structured
//     @ref etc::argpcli::positional_error_kind::capacity_exceeded error, never a growth
//     (tech-spec invariant 5). The walk keeps only a slot index and a per-slot
//     acceptance counter; there is no heap and no recursion.
//   * ADR 0005 (hybrid declaration): the tree is threaded as an `auto` non-type
//     template parameter, so @ref etc::argpcli::parse_positionals specializes on the
//     concrete tree value and reads the selected command's positionals directly
//     from the frozen pre-order table by index.
//
// Assignment rule (documented where the specs leave a conventional choice):
//
//   * Positionals are filled left-to-right. Each slot greedily accepts up to its
//     declared @ref etc::argpcli::positional_node::maximum_count_ tokens before the walk
//     advances to the next slot. Because the declaration validator
//     (`ordered_positionals`) guarantees required-before-optional order and at most
//     one variadic tail (a `maximum_count_ > 1` slot, which must be last), this
//     single greedy left-to-right pass is unambiguous: every leading slot has
//     capacity one and consumes exactly one token, and only the final slot may
//     absorb several. No backtracking is needed or performed.
//   * A slot that is @ref etc::argpcli::positional_node::required_ but receives no token
//     (the input ran out) is a structured
//     @ref etc::argpcli::positional_error_kind::missing_required error carrying the slot
//     index and the cursor position where the missing value would have appeared.
//     An optional slot that receives no token is silently absent — no occurrence,
//     no error.
//   * Tokens left over after the last declared slot is filled (including a command
//     with no positionals at all) are a structured
//     @ref etc::argpcli::positional_error_kind::too_many error carrying the position and
//     borrowed view of the first extra token — the "unexpected positional" category
//     the tech-spec error model names.
//   * Only the *first* structured error is retained; a missing-required slot
//     implies the input was already exhausted, so it cannot coexist with a
//     too-many tail, and a capacity overflow stops the walk immediately.
//
// Every token this stage is handed is positional by construction: it neither
// re-recognizes options nor consults the `--` terminator (the option side already
// consumed it). Under @ref etc::argpcli::parse_positionals that means everything the
// cursor still holds — including an option-shaped token in a post-`--`
// passthrough tail, which is assigned as an ordinary value. Under the composed
// permuting walk it means only the tokens that walk already classified as
// non-options; deciding which tokens those are is the option side's job, never
// this one's.
//
// Scope handed to later stages: the occurrence sequence and the first structured
// error are the seam the parse-error and typed-conversion stages consume; the
// positionals themselves are always *local* to the selected command (unlike
// options, positionals are not inherited from ancestors).
// ---------------------------------------------------------------------------

namespace etc::argpcli {

/**
 * @brief The default maximum number of positional occurrences one parse records.
 *
 * Dimensions the fixed-capacity occurrence array of @ref positional_parse when no
 * explicit bound is supplied. Overriding it selects a different bounded capacity;
 * exceeding the active bound is a structured
 * @ref positional_error_kind::capacity_exceeded error, never a growth.
 */
export inline constexpr std::size_t default_max_positional_occurrences = 32;

/**
 * @brief The classification of a positional-grammar failure.
 *
 * This stage records the *first* failure as a structured value for the later
 * parse-error stage (roadmap slug `parse-errors`) to map onto a diagnostic
 * category and format; this stage renders no prose. @ref none means the assignment
 * carried no error.
 */
export enum class positional_error_kind {
  none,             ///< No positional-grammar error occurred.
  missing_required, ///< A required positional slot received no value.
  too_many,         ///< More tokens remained than the declared positionals accept.
  capacity_exceeded ///< More occurrences appeared than the bound can hold.
};

/**
 * @brief A single structurally assigned positional occurrence.
 *
 * Records which declared positional slot (by its index within the selected
 * command's local positional array) a token filled and the raw, borrowed value
 * view. A variadic tail slot may appear in several consecutive occurrences, one
 * per token it absorbed. The value is a borrowed view into the caller's argv
 * storage (tech-spec invariant 4); it is valid only for that storage's lifetime.
 * Typed conversion is the later Milestone-3 stage's job. Data members precede the
 * accessors per the project layout convention.
 */
export struct positional_occurrence {
  /** @brief Index of the filled positional within the command's local positionals, or @ref npos. */
  std::size_t positional_index_{npos};
  /** @brief Zero-based argv token index at which the value appeared. */
  std::size_t token_index_{};
  /** @brief The raw, borrowed value view aliasing caller argv storage. */
  std::string_view value_{};

  /**
   * @brief The filled positional's index within the command's local positionals.
   * @return The positional index, or @ref npos when unset.
   */
  [[nodiscard]] constexpr auto positional_index() const -> std::size_t {
    return positional_index_;
  }

  /**
   * @brief The argv token index where the value appeared.
   * @return The zero-based token index.
   */
  [[nodiscard]] constexpr auto token_index() const -> std::size_t {
    return token_index_;
  }

  /**
   * @brief The raw, borrowed value view.
   * @return The assigned value.
   */
  [[nodiscard]] constexpr auto value() const -> std::string_view {
    return value_;
  }

  /**
   * @brief Compare two occurrences by their contents.
   * @return True when positional index, token index, and value all match.
   */
  constexpr auto operator==(positional_occurrence const&) const -> bool = default;
};

/**
 * @brief The first structured positional-grammar error, or
 *        @ref positional_error_kind::none.
 *
 * A minimal value carrying only what the later parse-error stage needs to classify
 * and format: the failure kind, the related positional slot index (@ref npos for a
 * too-many tail that belongs to no slot), the offending or missing argv token
 * index, and the borrowed offending token view (empty for a missing value). Data
 * members precede the accessors.
 */
export struct positional_error {
  /** @brief The failure classification; @ref positional_error_kind::none when no error occurred. */
  positional_error_kind kind_{positional_error_kind::none};
  /** @brief The related positional slot index, or @ref npos when none applies. */
  std::size_t positional_index_{npos};
  /** @brief The argv token index of the offending or missing token. */
  std::size_t token_index_{};
  /** @brief The offending token, borrowed from caller storage; empty for a missing value. */
  std::string_view token_{};

  /**
   * @brief The error classification.
   * @return The failure kind, or @ref positional_error_kind::none.
   */
  [[nodiscard]] constexpr auto kind() const -> positional_error_kind {
    return kind_;
  }

  /**
   * @brief The related positional slot index.
   * @return The slot index, or @ref npos when the error belongs to no slot.
   */
  [[nodiscard]] constexpr auto positional_index() const -> std::size_t {
    return positional_index_;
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
   * @return The borrowed token that triggered the error; empty for a missing value.
   */
  [[nodiscard]] constexpr auto token() const -> std::string_view {
    return token_;
  }

  /**
   * @brief Whether this value records a failure.
   * @return True when @ref kind_ is not @ref positional_error_kind::none.
   */
  [[nodiscard]] constexpr auto failed() const -> bool {
    return kind_ != positional_error_kind::none;
  }

  /**
   * @brief Compare two error signals by their contents.
   * @return True when kind, positional index, token index, and token all match.
   */
  constexpr auto operator==(positional_error const&) const -> bool = default;
};

/**
 * @brief The outcome of assigning a command's positional tokens.
 *
 * A value type owning a fixed-capacity sequence of @ref positional_occurrence plus
 * a logical count and the first structured @ref positional_error. It performs no
 * dynamic allocation and borrows no storage of its own beyond the value views
 * inside its occurrences (which alias caller argv storage). Data members precede
 * the accessors.
 *
 * @tparam MaxOccurrences Fixed capacity of the occurrence sequence.
 */
export template <std::size_t MaxOccurrences = default_max_positional_occurrences>
struct positional_parse {
  /** @brief Occurrence storage; only the first @ref count_ entries are valid. */
  std::array<positional_occurrence, MaxOccurrences> occurrences_{};
  /** @brief Number of valid occurrences. */
  std::size_t count_{};
  /** @brief The first structured error, or a @ref positional_error_kind::none value. */
  positional_error error_{};

  /**
   * @brief The number of recorded occurrences.
   * @return The occurrence count.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Whether no occurrences were recorded.
   * @return True when @ref count_ is zero.
   */
  [[nodiscard]] constexpr auto empty() const -> bool {
    return count_ == 0;
  }

  /**
   * @brief Access one recorded occurrence.
   * @param index Zero-based position; must be less than @ref count_.
   * @return The occurrence at @p index.
   */
  [[nodiscard]] constexpr auto operator[](std::size_t index) const -> positional_occurrence const& {
    return occurrences_.at(index);
  }

  /**
   * @brief A borrowed view over the recorded occurrences.
   * @return A span covering the first @ref count_ occurrences.
   */
  [[nodiscard]] constexpr auto occurrences() const -> std::span<positional_occurrence const> {
    return std::span<positional_occurrence const>{occurrences_.data(), count_};
  }

  /**
   * @brief Whether a positional-grammar error was recorded.
   * @return True when @ref error_ records a failure.
   */
  [[nodiscard]] constexpr auto has_error() const -> bool {
    return error_.failed();
  }

  /**
   * @brief The first structured grammar error.
   * @return The error signal; @ref positional_error_kind::none when assignment succeeded.
   */
  [[nodiscard]] constexpr auto error() const -> positional_error const& {
    return error_;
  }

  /**
   * @brief Compare two parses by their contents.
   * @return True when occurrences, count, and error all match.
   */
  constexpr auto operator==(positional_parse const&) const -> bool = default;
};

namespace detail {

// The left-to-right slot-filling state machine, factored out of
// @ref parse_positionals so the permuting walk in `:parse_state` can feed it
// one token at a time as those tokens are discovered *between* option tokens,
// while the staged @ref parse_positionals keeps driving it from a cursor. One
// definition of the assignment rule serves both, so the staged and permuted
// walks cannot drift apart.
//
// The machine holds only a slot index and a per-slot acceptance count, so it
// allocates nothing and never rescans: each token is offered exactly once, in
// input order, and lands in the first slot with remaining capacity.
template <auto Tree, std::size_t MaxOccurrences>
class positional_assigner {
  /** @brief The occurrences and first structured error recorded so far. */
  positional_parse<MaxOccurrences> _result{};
  /** @brief The slot currently accepting tokens. */
  std::size_t _slot{0};
  /** @brief Tokens the current slot has accepted. */
  std::size_t _accepted{0};

public:
  // Offer one token to the next slot with capacity. Returns false when the walk
  // must stop: the token belongs to no slot (too_many) or the occurrence store
  // is full (capacity_exceeded). The caller leaves its cursor on the offending
  // token, matching the staged contract.
  //
  // @p command_index names the command whose local positionals are filled, and
  // must be the same for every call on one assigner. It is an argument rather
  // than construction state because the composed walk discovers the command and
  // the first positional in the same pass: selection cannot descend once a
  // positional has been assigned, so the command is already final by the time
  // the first token is offered here.
  constexpr auto accept(std::size_t command_index, std::size_t token_index,
                        std::string_view value) -> bool {
    if (command_index >= Tree.size()) {
      return false;
    }
    auto const& command = Tree.nodes_[command_index];

    // Advance past slots that have reached their declared maximum. Validation
    // guarantees a positive maximum_count_, so every skipped slot took at least
    // one token and only the trailing slot may absorb several.
    while (_slot < command.positional_count_ &&
           _accepted >= command.positionals_[_slot].maximum_count_) {
      ++_slot;
      _accepted = 0;
    }

    if (_slot >= command.positional_count_) {
      if (!_result.has_error()) {
        _result.error_ = positional_error{.kind_ = positional_error_kind::too_many,
                                          .positional_index_ = npos,
                                          .token_index_ = token_index,
                                          .token_ = value};
      }
      return false;
    }
    if (_result.count_ >= MaxOccurrences) {
      if (!_result.has_error()) {
        _result.error_ = positional_error{.kind_ = positional_error_kind::capacity_exceeded,
                                          .positional_index_ = _slot,
                                          .token_index_ = token_index,
                                          .token_ = value};
      }
      return false;
    }

    _result.occurrences_[_result.count_] = positional_occurrence{
        .positional_index_ = _slot, .token_index_ = token_index, .value_ = value};
    ++_result.count_;
    ++_accepted;
    return true;
  }

  // Report the first required slot the input never filled. Slots before the
  // current one each took at least one token, so only the current slot and
  // those after it can be empty. @p command_index must match the accept calls.
  constexpr auto finish(std::size_t command_index, std::size_t end_index) -> void {
    if (command_index >= Tree.size() || _result.has_error()) {
      return;
    }
    auto const& command = Tree.nodes_[command_index];
    for (std::size_t slot = _slot; slot < command.positional_count_; ++slot) {
      std::size_t const accepted = slot == _slot ? _accepted : 0;
      if (accepted == 0 && command.positionals_[slot].required_) {
        _result.error_ = positional_error{.kind_ = positional_error_kind::missing_required,
                                          .positional_index_ = slot,
                                          .token_index_ = end_index,
                                          .token_ = std::string_view{}};
        return;
      }
    }
  }

  [[nodiscard]] constexpr auto result() const -> positional_parse<MaxOccurrences> const& {
    return _result;
  }
};

} // namespace detail

/**
 * @brief Assign a selected command's positional tokens to its declared slots.
 *
 * Beginning at the cursor's current token (which the option stage left at the
 * first positional or the post-`--` tail), drains every remaining token into the
 * command at @p command_index within @p Tree, filling its declared positionals
 * left-to-right. Each slot greedily accepts up to its
 * @ref positional_node::maximum_count_ tokens; because the declaration validator
 * orders positionals required-before-optional with at most one trailing variadic,
 * this single pass is unambiguous. Every assignment is recorded as a
 * @ref positional_occurrence naming the filled slot and its raw borrowed value.
 *
 * A required slot left without a token is a structured
 * @ref positional_error_kind::missing_required error; tokens remaining after the
 * last slot is filled are a @ref positional_error_kind::too_many error; and
 * exceeding @p MaxOccurrences is a @ref positional_error_kind::capacity_exceeded
 * error. Only the first error is retained. This function matches no options,
 * consults no `--` terminator (already consumed upstream), formats nothing, and
 * throws nothing.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter (ADR 0005); the positional set of one of its nodes is filled.
 * @tparam MaxOccurrences Fixed capacity of the recorded occurrence sequence.
 * @param command_index Pre-order index of the selected command whose local
 *        positionals apply (from @ref command_selection::index).
 * @param cursor The token cursor; consumed to exhaustion (or until an error or
 *        capacity stops it) and left positioned there.
 * @return The recorded occurrences and first structured error. Performs no dynamic
 *         allocation.
 */
export template <auto Tree, std::size_t MaxOccurrences = default_max_positional_occurrences>
[[nodiscard]] constexpr auto parse_positionals(std::size_t command_index, argument_cursor& cursor)
    -> positional_parse<MaxOccurrences> {
  detail::positional_assigner<Tree, MaxOccurrences> assigner{};
  while (!cursor.exhausted()) {
    if (!assigner.accept(command_index, cursor.index(), cursor.peek())) {
      break;
    }
    (void)cursor.advance();
  }
  assigner.finish(command_index, cursor.index());
  return assigner.result();
}

} // namespace etc::argpcli
