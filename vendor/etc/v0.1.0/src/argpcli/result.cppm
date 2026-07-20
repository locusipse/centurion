export module etc.argpcli:result;

import :declaration;
import :conversion;
import std;

// ---------------------------------------------------------------------------
// Command-specific typed result derivation
//
// ADR 0005 freezes this parse-only surface: the canonical structural tree is
// threaded as an `auto` NTTP and each command yields a tuple containing its
// local options followed by its local positionals. This partition derives that
// storage type only. Populating it from occurrences is deliberately separate:
// doing so requires the set/append/count/default/repetition semantics assigned
// to later Milestone-3 tasks. The existing parse_state remains the matched-
// command representation; its pre-order command_index selects the corresponding
// command_result<Tree, Index> without a runtime string map or dispatch coupling.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

namespace detail {

template <value_kind Kind>
consteval auto result_scalar_type() {
  if constexpr (Kind == value_kind::boolean) {
    return std::type_identity<bool>{};
  } else if constexpr (Kind == value_kind::signed_integer) {
    return std::type_identity<std::int64_t>{};
  } else if constexpr (Kind == value_kind::unsigned_integer) {
    return std::type_identity<std::uint64_t>{};
  } else if constexpr (Kind == value_kind::floating) {
    return std::type_identity<double>{};
  } else if constexpr (Kind == value_kind::text) {
    return std::type_identity<std::string_view>{};
  } else {
    return std::type_identity<choice_value>{};
  }
}

template <auto Tree, std::size_t Command, std::size_t Index,
          bool Valid = (Command < Tree.size()) && (Index < Tree.nodes_[Command].option_count_)>
struct option_result_derivation {
  static_assert(Valid, "argpcli typed result: option index out of range");
};

template <auto Tree, std::size_t Command, std::size_t Index>
struct option_result_derivation<Tree, Command, Index, true> {
  using type =
      typename decltype(result_scalar_type<Tree.nodes_[Command].options_[Index].value_>())::type;
};

template <auto Tree, std::size_t Command, std::size_t Index,
          bool Valid = (Command < Tree.size()) && (Index < Tree.nodes_[Command].positional_count_)>
struct positional_result_derivation {
  static_assert(Valid, "argpcli typed result: positional index out of range");
};

template <auto Tree, std::size_t Command, std::size_t Index>
struct positional_result_derivation<Tree, Command, Index, true> {
  using type = typename decltype(result_scalar_type<
                                 Tree.nodes_[Command].positionals_[Index].value_>())::type;
};

template <auto Tree, std::size_t Command, std::size_t... Options, std::size_t... Positionals>
consteval auto command_result_type(std::index_sequence<Options...>,
                                   std::index_sequence<Positionals...>)
    -> std::tuple<typename option_result_derivation<Tree, Command, Options>::type...,
                  typename positional_result_derivation<Tree, Command, Positionals>::type...>;

template <auto Tree, std::size_t Command, bool Valid = (Command < Tree.size())>
struct command_result_derivation {
  static_assert(Valid, "argpcli typed result: command index out of range");
};

template <auto Tree, std::size_t Command>
struct command_result_derivation<Tree, Command, true> {
  using type = decltype(command_result_type<Tree, Command>(
      std::make_index_sequence<Tree.nodes_[Command].option_count_>{},
      std::make_index_sequence<Tree.nodes_[Command].positional_count_>{}));
};

} // namespace detail

/**
 * @brief The scalar result type selected by one declaration value kind.
 *
 * Boolean, signed integer, unsigned integer, floating, text, and choice kinds
 * map respectively to `bool`, `std::int64_t`, `std::uint64_t`, `double`,
 * borrowed `std::string_view`, and @ref choice_value.
 *
 * @tparam Kind Declaration value category to map.
 */
export template <value_kind Kind>
using value_result_type = typename decltype(detail::result_scalar_type<Kind>())::type;

/**
 * @brief The typed field for one option in the canonical declaration tree.
 * @tparam Tree Canonical structural declaration passed as an `auto` NTTP.
 * @tparam Command Pre-order index of the command declaring the option.
 * @tparam Index Zero-based local option index.
 */
export template <auto Tree, std::size_t Command, std::size_t Index>
using option_result_type = typename detail::option_result_derivation<Tree, Command, Index>::type;

/**
 * @brief The typed field for one positional in the canonical declaration tree.
 * @tparam Tree Canonical structural declaration passed as an `auto` NTTP.
 * @tparam Command Pre-order index of the command declaring the positional.
 * @tparam Index Zero-based local positional index.
 */
export template <auto Tree, std::size_t Command, std::size_t Index>
using positional_result_type =
    typename detail::positional_result_derivation<Tree, Command, Index>::type;

/**
 * @brief Parse-only typed storage derived for one command in a declaration tree.
 *
 * The tuple contains the command's local options in declaration order followed
 * by its local positionals in declaration order. Its scalar types come from the
 * declaration itself, so a caller uses the matched pre-order index reported by
 * `parse_state::command_index()` to select the corresponding specialization
 * without a runtime string map. Text fields borrow caller-owned input storage;
 * the result must not outlive that storage. The tuple owns only fixed-size scalar
 * values and performs no allocation.
 *
 * This type is independent of callable dispatch. Applying option actions,
 * repeated/default storage, and populating the tuple from raw occurrences are
 * separate Milestone-3 layers.
 *
 * @tparam Tree Canonical structural declaration passed as an `auto` NTTP.
 * @tparam Command Pre-order index of the command whose result is derived.
 */
export template <auto Tree, std::size_t Command>
using command_result = typename detail::command_result_derivation<Tree, Command>::type;

} // namespace etc::argpcli
