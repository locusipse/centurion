#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

// Append options with and without a delimiter, plus a delimited integer
// append and a delimited default, so splitting composes with conversion,
// capacity preflight, and the default path.
constexpr auto tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "Delimited appends",
    .options_ = cli::options(cli::opt({.long_name_ = "--tag",
                                       .description_ = "Tags",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::append,
                                       .value_delimiter_ = ','}),
                             cli::opt({.long_name_ = "--plain",
                                       .description_ = "Unsplit values",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::append}),
                             cli::opt({.long_name_ = "--port",
                                       .description_ = "Ports",
                                       .value_ = cli::value_kind::unsigned_integer,
                                       .action_ = cli::option_action::append,
                                       .value_delimiter_ = ','}),
                             cli::opt({.long_name_ = "--path",
                                       .description_ = "Search path",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::append,
                                       .default_value_ = "lib:share",
                                       .value_delimiter_ = ':'})),
});
static_assert(cli::valid(tree));

template <std::size_t Count>
constexpr auto parsed(std::array<std::string_view, Count> const& storage) {
  return cli::parse<tree>(cli::borrowed_arguments::from_arguments(storage));
}

TEST_CASE("a delimited flag value appends one value per non-empty segment", "[delimiter]") {
  constexpr std::array<std::string_view, 2> tokens{"--tag=a,b,c", "--tag=,d,"};
  auto const state = parsed(tokens);
  REQUIRE_FALSE(state.failed());

  std::array<std::string_view, 8> storage{};
  auto const tags = cli::apply_option_action<tree, 0, 0>(state.options().occurrences(), storage);
  REQUIRE(tags.has_value());
  CHECK(tags->present());
  REQUIRE(tags->values().size() == 4);
  CHECK(tags->values()[0] == "a");
  CHECK(tags->values()[1] == "b");
  CHECK(tags->values()[2] == "c");
  CHECK(tags->values()[3] == "d");
  CHECK(tags->count() == 4);
}

TEST_CASE("an all-empty delimited value appends nothing but reports presence", "[delimiter]") {
  constexpr std::array<std::string_view, 1> tokens{"--tag=,"};
  auto const state = parsed(tokens);
  REQUIRE_FALSE(state.failed());

  std::array<std::string_view, 2> storage{};
  auto const tags = cli::apply_option_action<tree, 0, 0>(state.options().occurrences(), storage);
  REQUIRE(tags.has_value());
  CHECK(tags->present()); // the option occurred, even though it contributed no value
  CHECK(tags->values().empty());
}

TEST_CASE("an undelimited append keeps the whole value, delimiter and all", "[delimiter]") {
  constexpr std::array<std::string_view, 1> tokens{"--plain=a,b"};
  auto const state = parsed(tokens);
  REQUIRE_FALSE(state.failed());

  std::array<std::string_view, 2> storage{};
  auto const plain = cli::apply_option_action<tree, 0, 1>(state.options().occurrences(), storage);
  REQUIRE(plain.has_value());
  REQUIRE(plain->values().size() == 1);
  CHECK(plain->values()[0] == "a,b");
}

TEST_CASE("capacity preflight counts segments, not occurrences", "[delimiter]") {
  constexpr std::array<std::string_view, 1> tokens{"--tag=a,b,c"};
  auto const state = parsed(tokens);
  REQUIRE_FALSE(state.failed());

  std::array<std::string_view, 2> storage{};
  auto const tags = cli::apply_option_action<tree, 0, 0>(state.options().occurrences(), storage);
  REQUIRE_FALSE(tags.has_value());
  CHECK(tags.error().category_ == cli::option_action_error_category::capacity_exceeded);
  CHECK(tags.error().matched_count_ == 1);
  CHECK(tags.error().required_capacity_ == 3);
  CHECK(tags.error().available_capacity_ == 2);
  CHECK(storage[0].empty()); // preflight failure writes nothing
}

TEST_CASE("each delimited segment converts on its own", "[delimiter]") {
  constexpr std::array<std::string_view, 1> tokens{"--port=80,eight,443"};
  auto const state = parsed(tokens);
  REQUIRE_FALSE(state.failed());

  std::array<std::uint64_t, 4> storage{};
  auto const ports = cli::apply_option_action<tree, 0, 2>(state.options().occurrences(), storage);
  REQUIRE_FALSE(ports.has_value());
  CHECK(ports.error().category_ == cli::option_action_error_category::conversion_failed);
  CHECK(ports.error().written_count_ == 1); // the valid prefix ("80") is in place
  CHECK(storage[0] == 80);

  constexpr std::array<std::string_view, 1> good{"--port=80,443"};
  auto const ok_state = parsed(good);
  auto const ok = cli::apply_option_action<tree, 0, 2>(ok_state.options().occurrences(), storage);
  REQUIRE(ok.has_value());
  REQUIRE(ok->values().size() == 2);
  CHECK(ok->values()[0] == 80);
  CHECK(ok->values()[1] == 443);
}

TEST_CASE("a delimited default splits exactly like a supplied value", "[delimiter]") {
  constexpr std::array<std::string_view, 0> none{};
  auto const state = parsed(none);
  REQUIRE_FALSE(state.failed());

  std::array<std::string_view, 4> storage{};
  auto const path = cli::apply_option_action<tree, 0, 3>(state.options().occurrences(), storage);
  REQUIRE(path.has_value());
  CHECK_FALSE(path->present()); // defaulted, not supplied
  REQUIRE(path->values().size() == 2);
  CHECK(path->values()[0] == "lib");
  CHECK(path->values()[1] == "share");

  // A typed occurrence replaces the default entirely.
  constexpr std::array<std::string_view, 1> typed{"--path=bin"};
  auto const typed_state = parsed(typed);
  auto const bin = cli::apply_option_action<tree, 0, 3>(typed_state.options().occurrences(), storage);
  REQUIRE(bin.has_value());
  CHECK(bin->present());
  REQUIRE(bin->values().size() == 1);
  CHECK(bin->values()[0] == "bin");
}

} // namespace
