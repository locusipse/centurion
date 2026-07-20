#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

struct tagged_text {
  std::string_view text_{};

  constexpr auto operator==(tagged_text const&) const -> bool = default;
};

struct tagged_text_parser {
  using value_type = tagged_text;

  constexpr auto operator()(std::string_view input) const noexcept
      -> std::expected<value_type, etc::argpcli::conversion_error> {
    if (!input.starts_with('@')) {
      return std::unexpected(
          etc::argpcli::conversion_error{etc::argpcli::conversion_error_category::invalid, 0});
    }
    return tagged_text{input.substr(1)};
  }
};

struct throwing_parser {
  using value_type = int;

  auto operator()(std::string_view) const -> std::expected<int, etc::argpcli::conversion_error>;
};

struct foreign_error_parser {
  using value_type = int;

  auto operator()(std::string_view) const noexcept -> std::expected<int, int>;
};

struct mutable_parser {
  using value_type = int;

  auto operator()(std::string_view) noexcept -> std::expected<int, etc::argpcli::conversion_error>;
};

struct reference_value_parser {
  using value_type = int&;

  auto operator()(std::string_view) const noexcept -> int;
};

struct void_value_parser {
  using value_type = void;

  auto operator()(std::string_view) const noexcept -> void;
};

struct mismatched_value_parser {
  using value_type = int;

  auto operator()(std::string_view) const noexcept
      -> std::expected<long, etc::argpcli::conversion_error>;
};

struct stateful_text_parser {
  using value_type = std::string_view;

  std::array<char, 6> backing_{'o', 'w', 'n', 'e', 'd', '\0'};

  constexpr auto operator()(std::string_view) const noexcept
      -> std::expected<value_type, etc::argpcli::conversion_error> {
    return std::string_view{backing_.data(), backing_.size() - 1};
  }
};

template <typename Converter>
concept accepts_temporary_converter =
    requires(std::string_view input) { etc::argpcli::convert_custom(Converter{}, input); };

static_assert(etc::argpcli::value_parser<tagged_text_parser>);
static_assert(!etc::argpcli::value_parser<throwing_parser>);
static_assert(!etc::argpcli::value_parser<foreign_error_parser>);
static_assert(!etc::argpcli::value_parser<mutable_parser>);
static_assert(!etc::argpcli::value_parser<reference_value_parser>);
static_assert(!etc::argpcli::value_parser<void_value_parser>);
static_assert(!etc::argpcli::value_parser<mismatched_value_parser>);
static_assert(!accepts_temporary_converter<tagged_text_parser>);

} // namespace

TEST_CASE("built-in converters produce typed values", "[conversion]") {
  auto const true_value = etc::argpcli::convert_boolean("true");
  auto const false_value = etc::argpcli::convert_boolean("false");
  auto const signed_value = etc::argpcli::convert_signed_integer("-42");
  auto const unsigned_value = etc::argpcli::convert_unsigned_integer("42");
  auto const floating_value = etc::argpcli::convert_floating("1.25e2");
  std::string_view const text = "borrowed";

  REQUIRE(true_value == true);
  REQUIRE(false_value == false);
  REQUIRE(signed_value == -42);
  REQUIRE(unsigned_value == 42);
  REQUIRE(floating_value == 125.0);
  REQUIRE(etc::argpcli::convert_text(text).data() == text.data());
}

TEST_CASE("choice conversion preserves declared canonical identity", "[conversion][choice]") {
  static constexpr auto choices = etc::argpcli::choice_completion("json", "text");

  auto const converted = etc::argpcli::convert_choice("text", choices);

  REQUIRE(converted == etc::argpcli::choice_value{1});
  REQUIRE(etc::argpcli::choice_name(*converted, choices) == "text");
}

TEST_CASE("built-in converters reject malformed and unsupported tokens", "[conversion][error]") {
  using enum etc::argpcli::conversion_error_category;

  REQUIRE(etc::argpcli::convert_boolean("TRUE").error() == etc::argpcli::conversion_error{invalid, 0});
  REQUIRE(etc::argpcli::convert_boolean("truex").error() == etc::argpcli::conversion_error{invalid, 4});
  REQUIRE(etc::argpcli::convert_signed_integer("12x").error() == etc::argpcli::conversion_error{invalid, 2});
  REQUIRE(etc::argpcli::convert_unsigned_integer("-1").error().category_ == invalid);
  REQUIRE(etc::argpcli::convert_signed_integer("999999999999999999999999").error().category_ ==
          out_of_range);
  REQUIRE(etc::argpcli::convert_floating("1.0x").error() == etc::argpcli::conversion_error{invalid, 3});
  REQUIRE(etc::argpcli::convert_floating("nan").error().category_ == non_finite);
  REQUIRE(etc::argpcli::convert_floating("inf").error().category_ == non_finite);

  static constexpr auto choices = etc::argpcli::choice_completion("json", "text");
  REQUIRE(etc::argpcli::convert_choice("xml", choices).error().category_ == unknown_choice);
}

TEST_CASE("integer converters accept their exact 64-bit boundaries", "[conversion][integer]") {
  REQUIRE(etc::argpcli::convert_signed_integer("-9223372036854775808") ==
          std::numeric_limits<std::int64_t>::min());
  REQUIRE(etc::argpcli::convert_signed_integer("9223372036854775807") ==
          std::numeric_limits<std::int64_t>::max());
  REQUIRE(etc::argpcli::convert_unsigned_integer("18446744073709551615") ==
          std::numeric_limits<std::uint64_t>::max());
}

TEST_CASE("integer converters reject spellings immediately beyond their ranges",
          "[conversion][integer][error]") {
  using enum etc::argpcli::conversion_error_category;

  REQUIRE(etc::argpcli::convert_signed_integer("-9223372036854775809").error() ==
          etc::argpcli::conversion_error{out_of_range, 20});
  REQUIRE(etc::argpcli::convert_signed_integer("9223372036854775808").error() ==
          etc::argpcli::conversion_error{out_of_range, 19});
  REQUIRE(etc::argpcli::convert_unsigned_integer("18446744073709551616").error() ==
          etc::argpcli::conversion_error{out_of_range, 20});
}

TEST_CASE("numeric converters reject default-constructed empty views",
          "[conversion][error][empty]") {
  using enum etc::argpcli::conversion_error_category;
  std::string_view const empty;

  REQUIRE(etc::argpcli::convert_signed_integer(empty).error() == etc::argpcli::conversion_error{invalid, 0});
  REQUIRE(etc::argpcli::convert_unsigned_integer(empty).error() ==
          etc::argpcli::conversion_error{invalid, 0});
  REQUIRE(etc::argpcli::convert_floating(empty).error() == etc::argpcli::conversion_error{invalid, 0});
}

TEST_CASE("numeric suffix errors take precedence over overflowing prefixes",
          "[conversion][error][integer]") {
  using enum etc::argpcli::conversion_error_category;

  REQUIRE(etc::argpcli::convert_signed_integer("9223372036854775808x").error() ==
          etc::argpcli::conversion_error{invalid, 19});
  REQUIRE(etc::argpcli::convert_signed_integer("-9223372036854775809x").error() ==
          etc::argpcli::conversion_error{invalid, 20});
  REQUIRE(etc::argpcli::convert_unsigned_integer("18446744073709551616x").error() ==
          etc::argpcli::conversion_error{invalid, 20});
}

TEST_CASE("custom value parsers return typed success and structured failure",
          "[conversion][custom]") {
  constexpr tagged_text_parser parser;

  auto const first = etc::argpcli::convert_custom(parser, "@alpha");
  auto const second = etc::argpcli::convert_custom(parser, "@alpha");
  auto const failed = etc::argpcli::convert_custom(parser, "alpha");

  REQUIRE(first == tagged_text{"alpha"});
  REQUIRE(second == first);
  REQUIRE(failed.error() ==
          etc::argpcli::conversion_error{etc::argpcli::conversion_error_category::invalid, 0});
}

TEST_CASE("custom converted views retain the caller token identity",
          "[conversion][custom][borrowed]") {
  constexpr tagged_text_parser parser;
  char token[] = "@alpha";

  auto const converted = etc::argpcli::convert_custom(parser, std::string_view{token});
  token[1] = 'A';

  REQUIRE(converted->text_.data() == token + 1);
  REQUIRE(converted->text_ == "Alpha");
}

TEST_CASE("custom converted views may borrow from a live converter",
          "[conversion][custom][borrowed]") {
  stateful_text_parser parser;

  auto const converted = etc::argpcli::convert_custom(parser, "unused");
  parser.backing_[0] = 'O';

  REQUIRE(converted->data() == parser.backing_.data());
  REQUIRE(*converted == "Owned");
}
