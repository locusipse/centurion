export module etc.argpcli:actions;

import :conversion;
import :declaration;
import :option_grammar;
import :result;
import :validation;
import std;

namespace etc::argpcli {

/**
 * @brief Stable category for a failure while applying option occurrences.
 */
export enum class option_action_error_category {
  conversion_failed, ///< A value-bearing occurrence could not be converted.
  capacity_exceeded, ///< Caller-supplied append storage could not hold another value.
  counter_overflow,  ///< A bounded count destination cannot represent the exact count.
  out_of_range       ///< A converted integer violates the declared inclusive range.
};

/**
 * @brief Structured failure from allocation-free option-action application.
 *
 * The declaration identity is the declaring command/option pair recorded by the
 * raw occurrence, including when the option was inherited (a positional failure
 * records its slot in @ref positional_index_ instead). Token text remains
 * available through the caller-owned parse state; this value stores only stable
 * identity, conversion detail, append-capacity detail, and — for an
 * out-of-range failure — the declared permitted range, so a renderer can name
 * the argument and its bounds without re-deriving them.
 */
export struct option_action_error {
  /** @brief Failure category. */
  option_action_error_category category_{};
  /** @brief Conversion detail when @ref category_ is conversion_failed. */
  conversion_error conversion_{};
  /** @brief Index of the argv token whose occurrence failed. */
  std::size_t token_index_{};
  /** @brief Pre-order index of the command declaring the option. */
  std::size_t command_index_{npos};
  /** @brief Local index of the option within its declaring command. */
  std::size_t option_index_{npos};
  /** @brief Local index of the related positional, or @ref npos for an option failure. */
  std::size_t positional_index_{npos};
  /** @brief Declared inclusive lower bound for an out-of-range failure; absent otherwise. */
  integer_bound minimum_{};
  /** @brief Declared inclusive upper bound for an out-of-range failure; absent otherwise. */
  integer_bound maximum_{};
  /** @brief Total number of occurrences matching the requested option. */
  std::size_t matched_count_{};
  /** @brief Number of append values written before failure; zero for other actions. */
  std::size_t written_count_{};
  /** @brief Total append capacity required; zero for non-append failures. */
  std::size_t required_capacity_{};
  /** @brief Append capacity supplied by the caller; zero for non-append failures. */
  std::size_t available_capacity_{};
  /** @brief Largest value representable by a bounded counter; zero otherwise. */
  std::uintmax_t counter_limit_{};

  /**
   * @brief Compare two action failures by their structured contents.
   * @return True when every field is equal.
   */
  constexpr auto operator==(option_action_error const&) const -> bool = default;
};

/**
 * @brief Staged result of applying one declared option's action.
 *
 * This value deliberately does not redefine @ref command_result or prescribe
 * the future repeated-value container. `set`, `set_true`, and `set_false` expose
 * their scalar through @ref value; `append` exposes the populated prefix of
 * caller-owned storage through @ref values; and every action exposes its matched
 * occurrence count. The appended span and any text scalar borrow caller storage.
 *
 * @tparam Value Scalar conversion destination derived from the declaration.
 */
export template <typename Value>
struct option_action_state {
  /** @brief Scalar value produced by set or boolean flag actions. */
  Value value_{};
  /** @brief Populated caller-owned append storage, empty for other actions. */
  std::span<Value> values_{};
  /**
   * @brief Number of applied occurrences — or, for append, appended values.
   *
   * Append counts the values written (a delimited occurrence contributes one
   * per non-empty segment), so @ref values always spans exactly @ref count_
   * entries; every other action counts matching occurrences.
   */
  std::size_t count_{};
  /** @brief Whether at least one matching occurrence was applied. */
  bool present_{};

  /**
   * @brief Inspect the scalar action value.
   * @return The last converted set value, boolean flag value, or default value
   *         when absent or when the action is append/count.
   */
  [[nodiscard]] constexpr auto value() const -> Value const& {
    return value_;
  }

  /**
   * @brief Inspect values written by an append action.
   * @return The populated prefix of caller-owned append storage.
   */
  [[nodiscard]] constexpr auto values() const -> std::span<Value const> {
    return values_;
  }

  /**
   * @brief Inspect how many occurrences (or, for append, values) were applied.
   * @return The exact bounded count; see @ref count_.
   */
  [[nodiscard]] constexpr auto count() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Report whether the option occurred.
   * @return True when at least one matching occurrence was applied.
   */
  [[nodiscard]] constexpr auto present() const -> bool {
    return present_;
  }
};

namespace detail {

template <auto Tree, std::size_t Command, std::size_t Option>
[[nodiscard]] constexpr auto convert_option_occurrence(std::string_view input)
    -> std::expected<option_result_type<Tree, Command, Option>, conversion_error> {
  constexpr auto kind = Tree.nodes_[Command].options_[Option].value_;
  if constexpr (kind == value_kind::boolean) {
    return convert_boolean(input);
  } else if constexpr (kind == value_kind::signed_integer) {
    return convert_signed_integer(input);
  } else if constexpr (kind == value_kind::unsigned_integer) {
    return convert_unsigned_integer(input);
  } else if constexpr (kind == value_kind::floating) {
    return convert_floating(input);
  } else if constexpr (kind == value_kind::text) {
    return convert_text(input);
  } else {
    return convert_choice(input, Tree.nodes_[Command].options_[Option].completion_);
  }
}

// Whether a converted integer honors the declared inclusive bounds, read in
// the value's own domain. The overload set follows the two integer result
// types; validation guarantees bounds appear on no other kind.
[[nodiscard]] constexpr auto within_bounds(std::int64_t value, integer_bound const& minimum,
                                           integer_bound const& maximum) -> bool {
  return (!minimum.present_ || value >= minimum.signed_) &&
         (!maximum.present_ || value <= maximum.signed_);
}

[[nodiscard]] constexpr auto within_bounds(std::uint64_t value, integer_bound const& minimum,
                                           integer_bound const& maximum) -> bool {
  return (!minimum.present_ || value >= minimum.unsigned_) &&
         (!maximum.present_ || value <= maximum.unsigned_);
}

// The number of appended values one occurrence text contributes: the whole
// text when no delimiter is declared, otherwise its non-empty delimited
// segments (empty segments are skipped, so `a,,b` contributes two and an
// empty text contributes none).
[[nodiscard]] constexpr auto appended_value_count(std::string_view text, char delimiter)
    -> std::size_t {
  if (delimiter == no_delimiter) {
    return 1;
  }
  std::size_t count = 0;
  std::size_t begin = 0;
  while (begin <= text.size()) {
    auto const end = std::min(text.find(delimiter, begin), text.size());
    if (end > begin) {
      ++count;
    }
    begin = end + 1;
  }
  return count;
}

// Feed each appended value of one occurrence text to `sink` in input order,
// stopping at the sink's first reported failure. Segmentation matches
// `appended_value_count` exactly.
template <typename Sink>
[[nodiscard]] constexpr auto for_each_appended_value(std::string_view text, char delimiter,
                                                     Sink&& sink)
    -> std::optional<option_action_error> {
  if (delimiter == no_delimiter) {
    return sink(text);
  }
  std::size_t begin = 0;
  while (begin <= text.size()) {
    auto const end = std::min(text.find(delimiter, begin), text.size());
    if (end > begin) {
      if (auto failure = sink(text.substr(begin, end - begin))) {
        return failure;
      }
    }
    begin = end + 1;
  }
  return std::nullopt;
}

} // namespace detail

/**
 * @brief Apply all raw occurrences for one declared option without allocation.
 *
 * Occurrences are filtered by their declaring command/option identity, so the
 * same call works for local options and for an ancestor option inherited by the
 * matched command. `set` converts each occurrence and retains the last value;
 * `append` converts in input order into @p append_storage; `count` records the
 * exact bounded occurrence count; and `set_true`/`set_false` set their boolean
 * scalar on occurrence. An empty occurrence set succeeds with default-initialized state.
 * The count cannot wrap: it never exceeds the representable size of the input
 * span. A separately bounded counter destination and its overflow category are
 * intentionally left to the checked-counter result policy.
 *
 * An append option with a declared @ref option_node::value_delimiter_ splits
 * every occurrence value (typed, environment-synthesized, or defaulted alike)
 * into its non-empty delimited segments and appends one converted value per
 * segment; without a delimiter each occurrence contributes exactly its whole
 * value. An integer option or positional with declared
 * @ref option_node::minimum_ / @ref option_node::maximum_ bounds checks every
 * converted value against them, and a violation is a structured
 * @ref option_action_error_category::out_of_range failure carrying the
 * declaring identity and the permitted range.
 *
 * Append capacity is supplied explicitly by the caller. The implementation
 * first counts the values the matching occurrences contribute without
 * converting or writing. If the total exceeds the supplied capacity, capacity
 * failure takes precedence over any conversion failure and no values are
 * written. Otherwise conversion proceeds in input order. A later conversion
 * failure leaves the valid converted prefix in caller storage and reports its
 * exact length through @ref option_action_error::written_count_, together with
 * the total matching count and append-capacity fields. For a non-append
 * conversion failure, `written_count_`, `required_capacity_`, and
 * `available_capacity_` are zero; `matched_count_` still reports the total
 * matching occurrences.
 *
 * When no occurrence matched and the option declares a default, the default
 * text converts through the same converter (and the same delimiter splitting
 * and range checks) and lands as the scalar (`set`) or the appended values
 * (`append`); `present_` stays false, so a caller can still distinguish
 * "defaulted" from "supplied". Choosing the public repeated result container
 * remains separate result-population policy.
 *
 * @tparam Tree Canonical structural declaration passed as an `auto` NTTP.
 * @tparam Command Pre-order index of the command declaring the option.
 * @tparam Option Zero-based local option index within @p Command.
 * @param occurrences Raw occurrences, normally `parse_state::options().occurrences()`.
 * @param append_storage Caller-owned bounded destination used only by append.
 * @return Applied staged state, or stable conversion/capacity failure context.
 */
export template <auto Tree, std::size_t Command, std::size_t Option>
[[nodiscard]] constexpr auto
apply_option_action(std::span<option_occurrence const> occurrences,
                    std::span<option_result_type<Tree, Command, Option>> append_storage = {})
    -> std::expected<option_action_state<option_result_type<Tree, Command, Option>>,
                     option_action_error> {
  static_assert(coherent_actions(Tree), "argpcli declaration: incoherent option action");

  using value_type = option_result_type<Tree, Command, Option>;
  constexpr auto action = Tree.nodes_[Command].options_[Option].action_;
  constexpr auto kind = Tree.nodes_[Command].options_[Option].value_;
  constexpr auto delimiter = Tree.nodes_[Command].options_[Option].value_delimiter_;
  constexpr auto minimum = Tree.nodes_[Command].options_[Option].minimum_;
  constexpr auto maximum = Tree.nodes_[Command].options_[Option].maximum_;
  option_action_state<value_type> state{};

  // Preflight: count matching occurrences and, for append, the values they
  // contribute (a delimited occurrence contributes one per non-empty segment),
  // so a capacity failure takes precedence and writes nothing.
  std::size_t matched_count = 0;
  std::size_t required_values = 0;
  std::size_t first_excess_token_index = 0;
  for (auto const& occurrence : occurrences) {
    if (occurrence.command_index() != Command || occurrence.option_index() != Option) {
      continue;
    }
    if constexpr (action == option_action::append) {
      auto const contributed = detail::appended_value_count(occurrence.value(), delimiter);
      if (required_values <= append_storage.size() &&
          required_values + contributed > append_storage.size()) {
        first_excess_token_index = occurrence.token_index();
      }
      required_values += contributed;
    }
    ++matched_count;
  }

  if constexpr (action == option_action::append) {
    if (required_values > append_storage.size()) {
      return std::unexpected(option_action_error{
          .category_ = option_action_error_category::capacity_exceeded,
          .token_index_ = first_excess_token_index,
          .command_index_ = Command,
          .option_index_ = Option,
          .matched_count_ = matched_count,
          .required_capacity_ = required_values,
          .available_capacity_ = append_storage.size(),
      });
    }
  }

  // The structured range failure, shared by the set, append, and default
  // paths; the permitted bounds travel with the error so a renderer can name
  // them without re-deriving declaration data.
  auto out_of_range_error = [&](std::size_t token_index) {
    return option_action_error{
        .category_ = option_action_error_category::out_of_range,
        .token_index_ = token_index,
        .command_index_ = Command,
        .option_index_ = Option,
        .minimum_ = minimum,
        .maximum_ = maximum,
        .matched_count_ = matched_count,
    };
  };

  // Convert one contributed append value and write it; used by the occurrence
  // walk and the default path alike so splitting, conversion, and range
  // enforcement cannot diverge between them.
  auto append_one = [&](std::string_view segment,
                        std::size_t token_index) -> std::optional<option_action_error> {
    auto converted = detail::convert_option_occurrence<Tree, Command, Option>(segment);
    if (!converted) {
      return option_action_error{
          .category_ = option_action_error_category::conversion_failed,
          .conversion_ = converted.error(),
          .token_index_ = token_index,
          .command_index_ = Command,
          .option_index_ = Option,
          .matched_count_ = matched_count,
          .written_count_ = state.count_,
          .required_capacity_ = required_values,
          .available_capacity_ = append_storage.size(),
      };
    }
    if constexpr ((kind == value_kind::signed_integer || kind == value_kind::unsigned_integer) &&
                  (minimum.present_ || maximum.present_)) {
      if (!detail::within_bounds(*converted, minimum, maximum)) {
        return out_of_range_error(token_index);
      }
    }
    append_storage[state.count_] = *converted;
    ++state.count_;
    return std::nullopt;
  };

  for (auto const& occurrence : occurrences) {
    if (occurrence.command_index() != Command || occurrence.option_index() != Option) {
      continue;
    }

    state.present_ = true;
    if constexpr (action == option_action::set || action == option_action::append) {
      if constexpr (action == option_action::set) {
        if constexpr (kind == value_kind::boolean) {
          if (occurrence.negated()) {
            state.value_ = false;
            ++state.count_;
            continue;
          }
        }
        auto converted =
            detail::convert_option_occurrence<Tree, Command, Option>(occurrence.value());
        if (!converted) {
          return std::unexpected(option_action_error{
              .category_ = option_action_error_category::conversion_failed,
              .conversion_ = converted.error(),
              .token_index_ = occurrence.token_index(),
              .command_index_ = Command,
              .option_index_ = Option,
              .matched_count_ = matched_count,
          });
        }
        if constexpr ((kind == value_kind::signed_integer ||
                       kind == value_kind::unsigned_integer) &&
                      (minimum.present_ || maximum.present_)) {
          if (!detail::within_bounds(*converted, minimum, maximum)) {
            return std::unexpected(out_of_range_error(occurrence.token_index()));
          }
        }
        state.value_ = *converted;
      } else {
        // Append: one converted value per contribution (the whole occurrence
        // text, or each non-empty delimited segment), counted by `count_` so
        // `values()` spans exactly what was written.
        if (auto failure = detail::for_each_appended_value(
                occurrence.value(), delimiter, [&](std::string_view segment) {
                  return append_one(segment, occurrence.token_index());
                })) {
          return std::unexpected(*failure);
        }
        continue;
      }
    } else if constexpr (action == option_action::set_true) {
      state.value_ = !occurrence.negated();
    } else if constexpr (action == option_action::set_false) {
      state.value_ = false;
    }
    ++state.count_;
  }

  // Apply the declared default when the option never occurred. It is
  // converted by the same converter as a real occurrence — an unconvertible or
  // out-of-range default surfaces as a structured failure, never a silent
  // zero — and it is not an occurrence: `present_` stays false. An append
  // default splits through the same delimiter rule as a supplied value.
  if constexpr ((action == option_action::set || action == option_action::append) &&
                !Tree.nodes_[Command].options_[Option].default_value_.empty()) {
    if (!state.present_) {
      auto const default_text = Tree.nodes_[Command].options_[Option].default_value_.view();
      if constexpr (action == option_action::set) {
        auto converted = detail::convert_option_occurrence<Tree, Command, Option>(default_text);
        if (!converted) {
          return std::unexpected(option_action_error{
              .category_ = option_action_error_category::conversion_failed,
              .conversion_ = converted.error(),
              .command_index_ = Command,
              .option_index_ = Option,
          });
        }
        if constexpr ((kind == value_kind::signed_integer ||
                       kind == value_kind::unsigned_integer) &&
                      (minimum.present_ || maximum.present_)) {
          if (!detail::within_bounds(*converted, minimum, maximum)) {
            return std::unexpected(out_of_range_error(0));
          }
        }
        state.value_ = *converted;
      } else {
        auto const needed = detail::appended_value_count(default_text, delimiter);
        if (needed > append_storage.size()) {
          return std::unexpected(option_action_error{
              .category_ = option_action_error_category::capacity_exceeded,
              .command_index_ = Command,
              .option_index_ = Option,
              .required_capacity_ = needed,
              .available_capacity_ = append_storage.size(),
          });
        }
        if (auto failure = detail::for_each_appended_value(
                default_text, delimiter,
                [&](std::string_view segment) { return append_one(segment, 0); })) {
          return std::unexpected(*failure);
        }
        state.values_ = append_storage.first(state.count_);
      }
      return state;
    }
  }

  if constexpr (action == option_action::append) {
    state.values_ = append_storage.first(state.count_);
  }
  return state;
}

/**
 * @brief Apply a count action into an unsigned bounded destination transactionally.
 *
 * The exact matching occurrence count is staged in `std::size_t` first. If it
 * exceeds @p destination's representable maximum, the destination is unchanged
 * and a stable @ref option_action_error_category::counter_overflow failure names
 * the declaring command, option, first unrepresentable occurrence token, exact
 * required count, and destination limit. Otherwise the exact count is assigned.
 *
 * @tparam Tree Canonical structural declaration.
 * @tparam Command Command declaring the count option.
 * @tparam Option Local option index.
 * @tparam Counter Mutable, non-volatile unsigned integral destination type other than `bool`.
 * @param occurrences Raw occurrences to filter by declaring identity.
 * @param destination Counter to assign only after the preflight succeeds.
 * @return The ordinary staged action state, or structured overflow detail.
 */
export template <auto Tree, std::size_t Command, std::size_t Option, std::unsigned_integral Counter>
  requires(!std::same_as<std::remove_cv_t<Counter>, bool> && !std::is_const_v<Counter> &&
           !std::is_volatile_v<Counter>)
[[nodiscard]] constexpr auto apply_option_action(std::span<option_occurrence const> occurrences,
                                                 Counter& destination)
    -> std::expected<option_action_state<option_result_type<Tree, Command, Option>>,
                     option_action_error> {
  static_assert(Tree.nodes_[Command].options_[Option].action_ == option_action::count,
                "argpcli option action: bounded counter requires count action");

  auto const staged = apply_option_action<Tree, Command, Option>(occurrences);
  if (!staged) {
    return std::unexpected(staged.error());
  }

  auto const exact = staged->count();
  constexpr auto limit = std::numeric_limits<Counter>::max();
  constexpr auto counter_is_narrower =
      std::numeric_limits<Counter>::digits < std::numeric_limits<std::size_t>::digits;
  bool const overflow = counter_is_narrower && exact > static_cast<std::size_t>(limit);
  if (overflow) {
    std::size_t seen = 0;
    std::size_t first_excess_token = 0;
    for (auto const& occurrence : occurrences) {
      if (occurrence.command_index() == Command && occurrence.option_index() == Option &&
          ++seen == static_cast<std::size_t>(limit) + 1U) {
        first_excess_token = occurrence.token_index();
        break;
      }
    }
    return std::unexpected(option_action_error{
        .category_ = option_action_error_category::counter_overflow,
        .token_index_ = first_excess_token,
        .command_index_ = Command,
        .option_index_ = Option,
        .matched_count_ = exact,
        .counter_limit_ = limit,
    });
  }

  destination = static_cast<Counter>(exact);
  return staged;
}

namespace detail {

template <auto Tree, std::size_t Command, std::size_t Index>
[[nodiscard]] constexpr auto convert_positional_value(std::string_view input)
    -> std::expected<positional_result_type<Tree, Command, Index>, conversion_error> {
  constexpr auto kind = Tree.nodes_[Command].positionals_[Index].value_;
  if constexpr (kind == value_kind::boolean) {
    return convert_boolean(input);
  } else if constexpr (kind == value_kind::signed_integer) {
    return convert_signed_integer(input);
  } else if constexpr (kind == value_kind::unsigned_integer) {
    return convert_unsigned_integer(input);
  } else if constexpr (kind == value_kind::floating) {
    return convert_floating(input);
  } else if constexpr (kind == value_kind::text) {
    return convert_text(input);
  } else {
    return convert_choice(input, Tree.nodes_[Command].positionals_[Index].completion_);
  }
}

template <auto Tree, std::size_t Command>
consteval auto bindable_without_storage() -> bool {
  for (std::size_t option = 0; option < Tree.nodes_[Command].option_count_; ++option) {
    if (Tree.nodes_[Command].options_[option].action_ == option_action::append) {
      return false;
    }
  }
  return true;
}

} // namespace detail

/**
 * @brief Populate one command's typed result tuple from a completed parse.
 *
 * Fills @ref command_result for @p Command — its local options in declaration
 * order followed by its local positionals — by running each option through
 * @ref apply_option_action (so declared defaults land and conversion is the
 * grammar's own) and converting each positional's first occurrence. A `count`
 * option binds its presence into the boolean field; an absent optional
 * positional stays default-initialized (positionals declare no defaults).
 * Inherited ancestor options belong to their declaring command's tuple, not
 * this one.
 *
 * Commands with `append` options are rejected at compile time: appends write
 * into caller-owned storage, so bind them explicitly via
 * @ref apply_option_action. Text and choice fields borrow the parse state's
 * argv storage; the tuple must not outlive it.
 *
 * The first failure wins and is reported with the grammar's structured error;
 * a failing positional conversion or range check reports
 * @ref option_action_error with `option_index_` of @ref npos, the positional's
 * slot in `positional_index_`, and its token index. Declared integer bounds
 * are enforced on options and positionals alike (see @ref apply_option_action).
 *
 * @tparam Tree Canonical structural declaration passed as an `auto` NTTP.
 * @tparam Command Pre-order index of the command whose tuple is populated.
 * @param state The completed parse state for @p Tree.
 * @return The populated tuple, or the first structured binding failure.
 */
export template <auto Tree, std::size_t Command, typename State>
[[nodiscard]] constexpr auto bind_result(State const& state)
    -> std::expected<command_result<Tree, Command>, option_action_error> {
  static_assert(Command < Tree.size(), "argpcli typed result: command index out of range");
  static_assert(detail::bindable_without_storage<Tree, Command>(),
                "argpcli typed result: append options require caller storage; use "
                "apply_option_action");

  command_result<Tree, Command> result{};
  std::optional<option_action_error> failure{};

  [&]<std::size_t... Options>(std::index_sequence<Options...>) {
    (
        [&] {
          if (failure) {
            return;
          }
          auto applied = apply_option_action<Tree, Command, Options>(state.options().occurrences());
          if (!applied) {
            failure = applied.error();
            return;
          }
          if constexpr (Tree.nodes_[Command].options_[Options].action_ == option_action::count) {
            std::get<Options>(result) = applied->present();
          } else {
            std::get<Options>(result) = applied->value();
          }
        }(),
        ...);
  }(std::make_index_sequence<Tree.nodes_[Command].option_count_>{});

  constexpr std::size_t option_count = Tree.nodes_[Command].option_count_;
  [&]<std::size_t... Positionals>(std::index_sequence<Positionals...>) {
    (
        [&] {
          if (failure) {
            return;
          }
          if (state.positional_count(Positionals) == 0) {
            return;
          }
          auto converted = detail::convert_positional_value<Tree, Command, Positionals>(
              state.positional_value(Positionals));
          std::size_t token_index = 0;
          for (auto const& occurrence : state.positionals().occurrences()) {
            if (occurrence.positional_index() == Positionals) {
              token_index = occurrence.token_index();
              break;
            }
          }
          if (!converted) {
            failure = option_action_error{
                .category_ = option_action_error_category::conversion_failed,
                .conversion_ = converted.error(),
                .token_index_ = token_index,
                .command_index_ = Command,
                .option_index_ = npos,
                .positional_index_ = Positionals,
            };
            return;
          }
          constexpr auto positional_kind = Tree.nodes_[Command].positionals_[Positionals].value_;
          constexpr auto positional_minimum =
              Tree.nodes_[Command].positionals_[Positionals].minimum_;
          constexpr auto positional_maximum =
              Tree.nodes_[Command].positionals_[Positionals].maximum_;
          if constexpr ((positional_kind == value_kind::signed_integer ||
                         positional_kind == value_kind::unsigned_integer) &&
                        (positional_minimum.present_ || positional_maximum.present_)) {
            if (!detail::within_bounds(*converted, positional_minimum, positional_maximum)) {
              failure = option_action_error{
                  .category_ = option_action_error_category::out_of_range,
                  .token_index_ = token_index,
                  .command_index_ = Command,
                  .option_index_ = npos,
                  .positional_index_ = Positionals,
                  .minimum_ = positional_minimum,
                  .maximum_ = positional_maximum,
              };
              return;
            }
          }
          std::get<option_count + Positionals>(result) = *converted;
        }(),
        ...);
  }(std::make_index_sequence<Tree.nodes_[Command].positional_count_>{});

  if (failure) {
    return std::unexpected(*failure);
  }
  return result;
}

} // namespace etc::argpcli
