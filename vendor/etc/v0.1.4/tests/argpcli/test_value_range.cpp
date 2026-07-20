#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

// Integer range constraints across the shapes the declaration supports: a
// "positive" signed option (minimum only), a uint16-style port bound, a
// two-ended signed range with a default, a bounded append, and a bounded
// positional.
constexpr auto tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "Bounded integers",
    .options_ = cli::options(cli::opt({.long_name_ = "--jobs",
                                       .description_ = "Worker count",
                                       .value_ = cli::value_kind::signed_integer,
                                       .action_ = cli::option_action::set,
                                       .minimum_ = 1}),
                             cli::opt({.long_name_ = "--port",
                                       .description_ = "Listen port",
                                       .value_ = cli::value_kind::unsigned_integer,
                                       .action_ = cli::option_action::set,
                                       .maximum_ = 65535}),
                             cli::opt({.long_name_ = "--nice",
                                       .description_ = "Niceness",
                                       .value_ = cli::value_kind::signed_integer,
                                       .action_ = cli::option_action::set,
                                       .default_value_ = "0",
                                       .minimum_ = -20,
                                       .maximum_ = 19}),
                             cli::opt({.long_name_ = "--cpu",
                                       .description_ = "CPU list",
                                       .value_ = cli::value_kind::unsigned_integer,
                                       .action_ = cli::option_action::append,
                                       .value_delimiter_ = ',',
                                       .minimum_ = 0U,
                                       .maximum_ = 7U})),
});
static_assert(cli::valid(tree));

// A separate append-free tree for bind_result, which rejects commands with
// append options at compile time.
constexpr auto positional_tree = cli::cmd({
    .name_ = "steps",
    .summary_ = "Bounded positional",
    .positionals_ = cli::positionals(cli::pos({.name_ = "count",
                                               .description_ = "Repetitions",
                                               .value_ = cli::value_kind::signed_integer,
                                               .required_ = false,
                                               .minimum_ = 1,
                                               .maximum_ = 100})),
});
static_assert(cli::valid(positional_tree));

template <std::size_t Count>
constexpr auto parsed(std::array<std::string_view, Count> const& storage) {
  return cli::parse<tree>(cli::borrowed_arguments::from_arguments(storage));
}

TEST_CASE("a minimum of one subsumes positivity", "[range]") {
  constexpr std::array<std::string_view, 1> zero{"--jobs=0"};
  auto const state = parsed(zero);
  REQUIRE_FALSE(state.failed());

  auto const jobs = cli::apply_option_action<tree, 0, 0>(state.options().occurrences());
  REQUIRE_FALSE(jobs.has_value());
  CHECK(jobs.error().category_ == cli::option_action_error_category::out_of_range);
  CHECK(jobs.error().command_index_ == 0);
  CHECK(jobs.error().option_index_ == 0);
  CHECK(jobs.error().token_index_ == 0);
  CHECK(jobs.error().minimum_ == cli::integer_bound{1});
  CHECK_FALSE(jobs.error().maximum_.present());

  constexpr std::array<std::string_view, 1> one{"--jobs=1"};
  auto const ok = cli::apply_option_action<tree, 0, 0>(parsed(one).options().occurrences());
  REQUIRE(ok.has_value());
  CHECK(ok->value() == 1);
}

TEST_CASE("an unsigned maximum expresses a narrow integer target", "[range]") {
  constexpr std::array<std::string_view, 1> high{"--port=65536"};
  auto const port = cli::apply_option_action<tree, 0, 1>(parsed(high).options().occurrences());
  REQUIRE_FALSE(port.has_value());
  CHECK(port.error().category_ == cli::option_action_error_category::out_of_range);
  CHECK(port.error().maximum_ == cli::integer_bound{65535});

  constexpr std::array<std::string_view, 1> edge{"--port=65535"};
  auto const ok = cli::apply_option_action<tree, 0, 1>(parsed(edge).options().occurrences());
  REQUIRE(ok.has_value());
  CHECK(ok->value() == 65535);
}

TEST_CASE("a two-ended signed range accepts its edges and rejects beyond", "[range]") {
  for (auto const token : {std::string_view{"--nice=-20"}, std::string_view{"--nice=19"}}) {
    std::array<std::string_view, 1> const tokens{token};
    auto const state = cli::parse<tree>(cli::borrowed_arguments::from_arguments(tokens));
    auto const nice = cli::apply_option_action<tree, 0, 2>(state.options().occurrences());
    REQUIRE(nice.has_value());
  }
  constexpr std::array<std::string_view, 1> low{"--nice=-21"};
  auto const nice = cli::apply_option_action<tree, 0, 2>(parsed(low).options().occurrences());
  REQUIRE_FALSE(nice.has_value());
  CHECK(nice.error().category_ == cli::option_action_error_category::out_of_range);
  CHECK(nice.error().minimum_ == cli::integer_bound{-20});
  CHECK(nice.error().maximum_ == cli::integer_bound{19});
}

TEST_CASE("range violations are distinct from 64-bit conversion overflow", "[range]") {
  // Beyond uint64 entirely: the converter itself fails.
  constexpr std::array<std::string_view, 1> huge{"--port=99999999999999999999"};
  auto const overflow = cli::apply_option_action<tree, 0, 1>(parsed(huge).options().occurrences());
  REQUIRE_FALSE(overflow.has_value());
  CHECK(overflow.error().category_ == cli::option_action_error_category::conversion_failed);
  CHECK(overflow.error().conversion_.category_ == cli::conversion_error_category::out_of_range);
}

TEST_CASE("every delimited append segment honors the range", "[range]") {
  constexpr std::array<std::string_view, 1> tokens{"--cpu=0,3,8"};
  auto const state = parsed(tokens);
  std::array<std::uint64_t, 4> storage{};
  auto const cpus = cli::apply_option_action<tree, 0, 3>(state.options().occurrences(), storage);
  REQUIRE_FALSE(cpus.has_value());
  CHECK(cpus.error().category_ == cli::option_action_error_category::out_of_range);

  constexpr std::array<std::string_view, 1> good{"--cpu=0,3,7"};
  auto const ok =
      cli::apply_option_action<tree, 0, 3>(parsed(good).options().occurrences(), storage);
  REQUIRE(ok.has_value());
  REQUIRE(ok->values().size() == 3);
  CHECK(ok->values()[2] == 7);
}

TEST_CASE("positional ranges are enforced through bind_result", "[range]") {
  constexpr std::array<std::string_view, 1> zero{"0"};
  auto const state = cli::parse<positional_tree>(cli::borrowed_arguments::from_arguments(zero));
  REQUIRE_FALSE(state.failed());
  auto const bound = cli::bind_result<positional_tree, 0>(state);
  REQUIRE_FALSE(bound.has_value());
  CHECK(bound.error().category_ == cli::option_action_error_category::out_of_range);
  CHECK(bound.error().option_index_ == cli::npos);
  CHECK(bound.error().positional_index_ == 0);
  CHECK(bound.error().minimum_ == cli::integer_bound{1});
  CHECK(bound.error().maximum_ == cli::integer_bound{100});

  constexpr std::array<std::string_view, 1> mid{"42"};
  auto const mid_state = cli::parse<positional_tree>(cli::borrowed_arguments::from_arguments(mid));
  auto const ok = cli::bind_result<positional_tree, 0>(mid_state);
  REQUIRE(ok.has_value());
  CHECK(std::get<0>(*ok) == 42);
}

TEST_CASE("a defaulted value passes through the same range gate", "[range]") {
  constexpr std::array<std::string_view, 0> none{};
  auto const state = parsed(none);
  auto const nice = cli::apply_option_action<tree, 0, 2>(state.options().occurrences());
  REQUIRE(nice.has_value());
  CHECK_FALSE(nice->present());
  CHECK(nice->value() == 0);
}

} // namespace
