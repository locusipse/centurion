export module etc.argpcli:conversion;

import :declaration;
import std;

namespace etc::argpcli {

/**
 * @brief Stable category for a built-in value-conversion failure.
 */
export enum class conversion_error_category {
  invalid,       ///< The token is empty, malformed, or contains trailing input.
  out_of_range,  ///< The numeric token is outside the destination type's range.
  non_finite,    ///< The floating token denotes infinity or a NaN.
  unknown_choice ///< The token is not a member of the declared choice set.
};

/**
 * @brief A small structured failure returned by built-in converters.
 *
 * The position is a byte offset into the borrowed input token. For malformed
 * input it identifies the first unconsumed byte; for range and non-finite
 * failures it is the token length because the complete spelling was consumed.
 */
export struct conversion_error {
  /** @brief Stable failure category. */
  conversion_error_category category_{};
  /** @brief Byte offset into the input token associated with the failure. */
  std::size_t position_{};

  /**
   * @brief Compare two conversion failures.
   * @return True when category and input position are equal.
   */
  constexpr auto operator==(conversion_error const&) const -> bool = default;
};

/**
 * @brief Canonical identity of a value in a declared choice set.
 *
 * The index addresses the declaration's ordered choice metadata and owns no
 * text. Use @ref choice_name with the same metadata to inspect its canonical
 * spelling.
 */
export struct choice_value {
  /** @brief Zero-based index in the declaration's choice candidates. */
  std::size_t index_{};

  /**
   * @brief Compare two choice identities.
   * @return True when both identify the same candidate index.
   */
  constexpr auto operator==(choice_value const&) const -> bool = default;
};

namespace detail {

template <typename Converter>
concept supported_parser_value = requires { typename Converter::value_type; } &&
                                 (!std::is_void_v<typename Converter::value_type>) &&
                                 (!std::is_reference_v<typename Converter::value_type>);

template <supported_parser_value Converter>
using parser_result = std::expected<typename Converter::value_type, conversion_error>;

} // namespace detail

/**
 * @brief Contract for an allocation-free caller-supplied value converter.
 * @tparam Converter Immutable callable type that converts one borrowed token.
 *
 * A conforming converter exposes a non-void, non-reference `value_type` and is
 * callable through a const reference with one `std::string_view`. The call must
 * be `noexcept` and return exactly
 * `std::expected<value_type, conversion_error>`, so ordinary invalid input uses
 * the same structured failure seam as the fallible built-in converters.
 *
 * @note The concept checks the callable shape and non-throwing boundary. The
 * converter author is responsible for the semantic requirements: invocation
 * for a given converter value and token is deterministic, the call performs no
 * dynamic allocation, and any view in the returned value does not outlive the
 * input or converter storage that it aliases.
 */
export template <typename Converter>
concept value_parser = detail::supported_parser_value<Converter> &&
                       requires(Converter const& converter, std::string_view input) {
                         {
                           converter(input)
                         } noexcept -> std::same_as<detail::parser_result<Converter>>;
                       };

/**
 * @brief Invoke a caller-supplied converter through the standard conversion seam.
 * @tparam Converter Deduced lvalue-reference type whose underlying type
 * satisfies @ref value_parser.
 * @param converter Immutable converter value to invoke.
 * @param input Borrowed token whose storage remains owned by the caller.
 * @return The typed converted value, or a structured conversion failure.
 * @note The converter must be an lvalue and is invoked as const. This function
 * does not copy @p input. Views in a successful value may borrow either the
 * input storage or storage owned by the converter. Such views must not outlive
 * the corresponding input storage or converter object.
 */
export template <typename Converter>
  requires std::is_lvalue_reference_v<Converter&&> &&
           (!std::is_volatile_v<std::remove_reference_t<Converter>>) &&
           value_parser<std::remove_cvref_t<Converter>>
constexpr auto convert_custom(Converter&& converter, std::string_view input) noexcept
    -> detail::parser_result<std::remove_cvref_t<Converter>> {
  using converter_type = std::remove_cvref_t<Converter>;
  return static_cast<converter_type const&>(converter)(input);
}

namespace detail {

template <typename Value>
constexpr auto convert_number(std::string_view input) -> std::expected<Value, conversion_error> {
  if (input.empty()) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, 0});
  }

  Value value{};
  auto const* const begin = input.data();
  auto const* const end = begin + input.size();
  auto const conversion = std::from_chars(begin, end, value);
  auto const position = static_cast<std::size_t>(conversion.ptr - begin);

  if (conversion.ptr != end) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, position});
  }
  if (conversion.ec == std::errc::result_out_of_range) {
    return std::unexpected(conversion_error{conversion_error_category::out_of_range, input.size()});
  }
  if (conversion.ec != std::errc{}) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, position});
  }
  return value;
}

constexpr auto matching_prefix_size(std::string_view input, std::string_view expected)
    -> std::size_t {
  std::size_t position{};
  while (position < input.size() && position < expected.size() &&
         input[position] == expected[position]) {
    ++position;
  }
  return position;
}

} // namespace detail

/**
 * @brief Convert an exact lowercase boolean token.
 * @param input Borrowed token to convert; accepted spellings are `true` and `false`.
 * @return The boolean value, or a structured invalid-input failure.
 */
export constexpr auto convert_boolean(std::string_view input)
    -> std::expected<bool, conversion_error> {
  if (input == "true") {
    return true;
  }
  if (input == "false") {
    return false;
  }
  auto const position = std::max(detail::matching_prefix_size(input, "true"),
                                 detail::matching_prefix_size(input, "false"));
  return std::unexpected(conversion_error{conversion_error_category::invalid, position});
}

/**
 * @brief Convert a base-10 signed integer with checked range and full-token consumption.
 * @param input Borrowed token to convert.
 * @return The converted 64-bit value, or a structured conversion failure.
 */
export constexpr auto convert_signed_integer(std::string_view input)
    -> std::expected<std::int64_t, conversion_error> {
  return detail::convert_number<std::int64_t>(input);
}

/**
 * @brief Convert a base-10 unsigned integer with checked range and full-token consumption.
 * @param input Borrowed token to convert.
 * @return The converted 64-bit value, or a structured conversion failure.
 */
export constexpr auto convert_unsigned_integer(std::string_view input)
    -> std::expected<std::uint64_t, conversion_error> {
  return detail::convert_number<std::uint64_t>(input);
}

/**
 * @brief Convert a locale-independent finite double with full-token consumption.
 *
 * Runtime-only, unlike the sibling converters: libc++'s floating
 * `std::from_chars` is not constant-evaluable, so declaring this `constexpr`
 * would be a promise no call could keep (and, for a non-template, ill-formed
 * NDR). Revisit when constexpr floating from_chars lands in the toolchain.
 *
 * @param input Borrowed token to convert.
 * @return The converted finite value, or a structured conversion failure.
 */
export auto convert_floating(std::string_view input)
    -> std::expected<double, conversion_error> {
  auto converted = detail::convert_number<double>(input);
  if (converted && !std::isfinite(*converted)) {
    return std::unexpected(conversion_error{conversion_error_category::non_finite, input.size()});
  }
  return converted;
}

/**
 * @brief Preserve a text token as a borrowed view without interpretation.
 * @param input Borrowed token to preserve.
 * @return The same view, including an empty view.
 */
export constexpr auto convert_text(std::string_view input) -> std::string_view {
  return input;
}

/**
 * @brief Convert a token to the canonical identity of a declared choice.
 * @tparam Caps Capacity profile of the declaration metadata.
 * @param input Borrowed token to match exactly.
 * @param metadata Choice completion metadata from the argument declaration.
 * @return The candidate index, or a structured unknown-choice failure.
 */
export template <capacities Caps>
constexpr auto convert_choice(std::string_view input, completion<Caps> const& metadata)
    -> std::expected<choice_value, conversion_error> {
  if (metadata.kind_ != completion_kind::choices) {
    return std::unexpected(conversion_error{conversion_error_category::unknown_choice, 0});
  }
  for (std::size_t index = 0; index < metadata.candidates_.size(); ++index) {
    if (metadata.candidates_[index].view() == input) {
      return choice_value{index};
    }
  }
  return std::unexpected(conversion_error{conversion_error_category::unknown_choice, 0});
}

/**
 * @brief Inspect the canonical spelling of a converted choice identity.
 * @tparam Caps Capacity profile of the declaration metadata.
 * @param value Choice identity returned by @ref convert_choice.
 * @param metadata The same choice metadata used for conversion.
 * @return A view borrowed from immutable declaration metadata.
 * @pre @p value was returned for @p metadata and its index remains in range.
 */
export template <capacities Caps>
constexpr auto choice_name(choice_value value, completion<Caps> const& metadata)
    -> std::string_view {
  return metadata.candidates_[value.index_].view();
}

} // namespace etc::argpcli
