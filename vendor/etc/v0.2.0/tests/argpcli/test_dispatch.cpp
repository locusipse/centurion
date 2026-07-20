#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

// A representative tree: a root with a counted flag, one leaf taking a
// required positional, and one bare command group with a child.
constexpr auto tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "A dispatchable tool",
    .options_ = cli::options(cli::opt({.long_name_ = "--verbose",
                                       .short_name_ = 'v',
                                       .description_ = "Increase verbosity",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::count})),
    .cmds_ = cli::cmds(
        cli::cmd({
            .name_ = "run",
            .summary_ = "Run a target",
            .positionals_ = cli::positionals(cli::pos({.name_ = "target",
                                                       .description_ = "Target to run",
                                                       .value_ = cli::value_kind::text,
                                                       .required_ = true,
                                                       .maximum_count_ = 1})),
        }),
        cli::cmd({
            .name_ = "task",
            .summary_ = "Task operations",
            .cmds_ = cli::cmds(cli::cmd({.name_ = "list", .summary_ = "List tasks"})),
        })),
});

// find_command resolves root-first canonical paths at compile time; the
// resulting indices match the pre-order layout.
static_assert(cli::find_command<tree>() == 0);
static_assert(cli::find_command<tree>("run") == 1);
static_assert(cli::find_command<tree>("task") == 2);
static_assert(cli::find_command<tree>("task", "list") == 3);

TEST_CASE("dispatch invokes the handler bound to the selected command", "[dispatch]") {
  cli::dispatcher<tree> dispatcher;
  using state_type = decltype(dispatcher)::state_type;

  std::string_view seen_target{};
  auto run_handler = [&](state_type const& state) -> int {
    seen_target = state.positional_value(0);
    return 7;
  };
  auto list_handler = [](state_type const&) -> int { return 11; };
  dispatcher.on<cli::find_command<tree>("run")>(run_handler);
  dispatcher.on<cli::find_command<tree>("task", "list")>(list_handler);

  constexpr std::array<std::string_view, 2> run_tokens{"run", "demo"};
  auto const run_state = cli::parse<tree>(cli::borrowed_arguments::from_arguments(run_tokens));
  REQUIRE_FALSE(run_state.failed());

  auto const run_outcome = dispatcher.dispatch(run_state);
  REQUIRE(run_outcome.has_value());
  CHECK(*run_outcome == 7);
  CHECK(seen_target == "demo");

  constexpr std::array<std::string_view, 2> list_tokens{"task", "list"};
  auto const list_state = cli::parse<tree>(cli::borrowed_arguments::from_arguments(list_tokens));
  auto const list_outcome = dispatcher.dispatch(list_state);
  REQUIRE(list_outcome.has_value());
  CHECK(*list_outcome == 11);
}

TEST_CASE("a handlerless command group reports no_handler with its index", "[dispatch]") {
  cli::dispatcher<tree> dispatcher;

  constexpr std::array<std::string_view, 1> tokens{"task"};
  auto const state = cli::parse<tree>(cli::borrowed_arguments::from_arguments(tokens));

  auto const outcome = dispatcher.dispatch(state);
  REQUIRE_FALSE(outcome.has_value());
  CHECK(outcome.error().category_ == cli::dispatch_error_category::no_handler);
  CHECK(outcome.error().command_index_ == cli::find_command<tree>("task"));

  // The reported index routes straight to that command's help page.
  CHECK_FALSE(cli::help_for<tree>(outcome.error().command_index_).empty());
}

TEST_CASE("a stateless default parse state reports no_command", "[dispatch]") {
  cli::dispatcher<tree> dispatcher;
  decltype(dispatcher)::state_type state{};

  auto const outcome = dispatcher.dispatch(state);
  REQUIRE_FALSE(outcome.has_value());
  CHECK(outcome.error().category_ == cli::dispatch_error_category::no_command);
}

TEST_CASE("const callables bind and dispatch", "[dispatch]") {
  cli::dispatcher<tree> dispatcher;
  using state_type = decltype(dispatcher)::state_type;

  auto const handler = [](state_type const&) -> int { return 5; };
  dispatcher.on<0>(handler);

  constexpr std::array<std::string_view, 0> tokens{};
  auto const state = cli::parse<tree>(cli::borrowed_arguments::from_arguments(tokens));
  auto const outcome = dispatcher.dispatch(state);
  REQUIRE(outcome.has_value());
  CHECK(*outcome == 5);
}

TEST_CASE("bindings are non-owning references to caller-owned handlers", "[dispatch]") {
  cli::dispatcher<tree> dispatcher;
  using state_type = decltype(dispatcher)::state_type;

  int invocations = 0;
  auto counting = [&](state_type const&) -> int {
    ++invocations;
    return 0;
  };
  dispatcher.on<0>(counting);
  CHECK(dispatcher.bound(0));
  CHECK_FALSE(dispatcher.bound(cli::find_command<tree>("run")));

  constexpr std::array<std::string_view, 0> tokens{};
  auto const state = cli::parse<tree>(cli::borrowed_arguments::from_arguments(tokens));
  REQUIRE(dispatcher.dispatch(state).has_value());
  REQUIRE(dispatcher.dispatch(state).has_value());
  CHECK(invocations == 2);

  // Rebinding replaces the previous handler in place.
  auto replacement = [](state_type const&) -> int { return 42; };
  dispatcher.on<0>(replacement);
  auto const outcome = dispatcher.dispatch(state);
  REQUIRE(outcome.has_value());
  CHECK(*outcome == 42);
  CHECK(invocations == 2);
}

} // namespace
