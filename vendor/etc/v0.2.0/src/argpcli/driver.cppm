export module etc.argpcli:driver;

import :actions;
import :conversion;
import :declaration;
import :dispatch;
import :help;
import :input;
import :names;
import :parse_errors;
import :parse_state;
import std;

// ---------------------------------------------------------------------------
// The one-call composition: parse → help → diagnostic → dispatch
//
// Everything below this partition is allocation-free and presentation-
// agnostic; this partition is deliberately the opposite — it renders
// structured errors as terminal prose (allocating a std::string) and writes
// pages to streams, restoring the four-line main() a CLI consumer wants:
//
//   auto main(int argc, char** argv) -> int {
//     etc::argpcli::dispatcher<tree> handlers;
//     handlers.on<etc::argpcli::find_command<tree>("run")>(run_handler);
//     return etc::argpcli::run<tree>(handlers, argc, argv);
//   }
//
// Help requests (the parse-recognized --help/-h) print the compile-time page
// and exit 0. Parse failures render a one-line diagnostic and exit 2. A
// selected command without a handler prints its own help page and exits 2 —
// the bare-command-group convention.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

namespace detail {

inline auto append_quoted(std::string& text, std::string_view token) -> void {
  text.push_back('\'');
  text.append(token);
  text.push_back('\'');
}

template <auto Tree>
auto append_constraint_members(std::string& text, std::size_t command_index,
                               std::size_t constraint_index) -> void {
  auto const& members = Tree.nodes_[command_index].constraints_[constraint_index].members_;
  for (std::size_t member = 0; member < members.size(); ++member) {
    if (member != 0) {
      text.append(", ");
    }
    text.append(members[member].view());
  }
}

} // namespace detail

/**
 * @brief Render a structured parse failure as one line of terminal prose.
 *
 * The only allocating convenience in the module: parsing stays
 * allocation-free, presentation does not need to. Declaration context
 * (option long names, positional names, constraint members) is read from the
 * tree; the offending token is quoted verbatim.
 *
 * @tparam Tree The declaration tree the error refers into.
 * @param failure The structured failure, typically `state.error()`.
 * @return The rendered message, or an empty string for
 *         @ref parse_error_category::none.
 */
export template <auto Tree>
[[nodiscard]] auto describe(parse_error const& failure) -> std::string {
  std::string text;
  switch (failure.category()) {
  case parse_error_category::none:
    break;
  case parse_error_category::unknown_command:
    text = "unknown command ";
    detail::append_quoted(text, failure.token());
    break;
  case parse_error_category::unknown_long_option:
    text = "unknown option ";
    detail::append_quoted(text, failure.token());
    break;
  case parse_error_category::unknown_short_option:
    text = "unknown option '-";
    text.push_back(failure.short_name());
    text.push_back('\'');
    break;
  case parse_error_category::missing_option_value:
    text = "option ";
    detail::append_quoted(text, failure.token());
    text.append(" expects a value");
    break;
  case parse_error_category::unexpected_option_value:
    text = "option ";
    detail::append_quoted(text, failure.token());
    text.append(" does not take a value");
    break;
  case parse_error_category::missing_required_positional:
    text = "missing required ";
    detail::append_quoted(
        text,
        Tree.nodes_[failure.command_index()].positionals_[failure.positional_index()].name_.view());
    break;
  case parse_error_category::too_many_positionals:
    text = "unexpected argument ";
    detail::append_quoted(text, failure.token());
    break;
  case parse_error_category::capacity_exceeded:
    text = "too many occurrences near ";
    detail::append_quoted(text, failure.token());
    break;
  case parse_error_category::missing_required_option:
    text = "missing required option ";
    detail::append_quoted(
        text, Tree.nodes_[failure.command_index()].options_[failure.option_index()].long_name_.view());
    break;
  case parse_error_category::constraint_violation: {
    auto const kind =
        Tree.nodes_[failure.command_index()].constraints_[failure.constraint_index()].kind_;
    switch (kind) {
    case constraint_kind::mutual_exclusion:
      text = "options ";
      detail::append_constraint_members<Tree>(text, failure.command_index(),
                                              failure.constraint_index());
      text.append(" are mutually exclusive");
      break;
    case constraint_kind::at_least_one:
      text = "at least one of ";
      detail::append_constraint_members<Tree>(text, failure.command_index(),
                                              failure.constraint_index());
      text.append(" is required");
      break;
    case constraint_kind::exactly_one:
      text = "exactly one of ";
      detail::append_constraint_members<Tree>(text, failure.command_index(),
                                              failure.constraint_index());
      text.append(" is required");
      break;
    }
    break;
  }
  }
  return text;
}

namespace detail {

// Name the argument a typed-conversion failure concerns: an option by its
// canonical long name, a positional by its declared name. Both are read from
// the tree, so a renderer never needs the declaration threaded alongside the
// error.
template <auto Tree>
auto append_argument_name(std::string& text, option_action_error const& failure) -> void {
  if (failure.command_index_ >= Tree.size()) {
    return;
  }
  auto const& command = Tree.nodes_[failure.command_index_];
  if (failure.option_index_ != npos && failure.option_index_ < command.option_count_) {
    append_quoted(text, command.options_[failure.option_index_].long_name_.view());
    return;
  }
  if (failure.positional_index_ != npos && failure.positional_index_ < command.positional_count_) {
    append_quoted(text, command.positionals_[failure.positional_index_].name_.view());
  }
}

// Render the declared inclusive range in the argument's own domain. Validation
// guarantees bounds only ever sit on an integer kind, and that each present
// bound is expressible there, so the signed/unsigned choice below is exact.
template <auto Tree>
auto append_permitted_range(std::string& text, option_action_error const& failure) -> void {
  auto const& minimum = failure.minimum_;
  auto const& maximum = failure.maximum_;
  auto unsigned_domain = [&] {
    if (failure.command_index_ >= Tree.size()) {
      return false;
    }
    auto const& command = Tree.nodes_[failure.command_index_];
    if (failure.option_index_ != npos && failure.option_index_ < command.option_count_) {
      return command.options_[failure.option_index_].value_ == value_kind::unsigned_integer;
    }
    if (failure.positional_index_ != npos &&
        failure.positional_index_ < command.positional_count_) {
      return command.positionals_[failure.positional_index_].value_ ==
             value_kind::unsigned_integer;
    }
    return false;
  }();
  auto render = [&](integer_bound const& bound) {
    if (unsigned_domain) {
      std::format_to(std::back_inserter(text), "{}", bound.unsigned_);
    } else {
      std::format_to(std::back_inserter(text), "{}", bound.signed_);
    }
  };

  if (minimum.present() && maximum.present()) {
    text.append(" (expected ");
    render(minimum);
    text.append(" to ");
    render(maximum);
    text.push_back(')');
  } else if (minimum.present()) {
    text.append(" (expected at least ");
    render(minimum);
    text.push_back(')');
  } else if (maximum.present()) {
    text.append(" (expected at most ");
    render(maximum);
    text.push_back(')');
  }
}

} // namespace detail

/**
 * @brief Render a typed-conversion failure as one line of terminal prose.
 *
 * The @ref option_action_error counterpart of @ref describe(parse_error const&):
 * where that renders the token walk's failures, this renders what
 * @ref apply_option_action and @ref bind_result report — a value that parsed as
 * a token but could not become the declared type. Every consumer of those two
 * otherwise hand-writes this, and the range wording is the part that diverges.
 *
 * Declaration context (the argument's name, and the declared bounds for an
 * out-of-range failure) is read from @p Tree, so the caller passes only the
 * error. The prose matches the sibling overload's style: lower-case, no
 * trailing period, offending text quoted.
 *
 * @tparam Tree The declaration tree the error refers into.
 * @param failure The structured failure from a typed-conversion call.
 * @return The rendered message; never empty, since every category names a
 *         failure (unlike a `parse_error`, which has a `none` state).
 */
export template <auto Tree>
[[nodiscard]] auto describe(option_action_error const& failure) -> std::string {
  std::string text;
  switch (failure.category_) {
  case option_action_error_category::conversion_failed:
    text = "invalid value for ";
    detail::append_argument_name<Tree>(text, failure);
    switch (failure.conversion_.category_) {
    case conversion_error_category::invalid:
      text.append(": not a valid value");
      break;
    case conversion_error_category::out_of_range:
      text.append(": out of range for its type");
      break;
    case conversion_error_category::non_finite:
      text.append(": not a finite number");
      break;
    case conversion_error_category::unknown_choice:
      text.append(": not one of the permitted choices");
      break;
    }
    break;
  case option_action_error_category::out_of_range:
    text = "value out of range for ";
    detail::append_argument_name<Tree>(text, failure);
    detail::append_permitted_range<Tree>(text, failure);
    break;
  case option_action_error_category::capacity_exceeded:
    text = "too many values for ";
    detail::append_argument_name<Tree>(text, failure);
    std::format_to(std::back_inserter(text), " (room for {}, got {})",
                   failure.available_capacity_, failure.required_capacity_);
    break;
  case option_action_error_category::counter_overflow:
    text = "too many occurrences of ";
    detail::append_argument_name<Tree>(text, failure);
    std::format_to(std::back_inserter(text), " (at most {})", failure.counter_limit_);
    break;
  }
  return text;
}

/**
 * @brief Parse, route help and failures, and dispatch — the whole CLI turn.
 *
 * A help request prints the matched command's compile-time page to @p out and
 * returns 0. A parse failure prints the rendered diagnostic to @p err and
 * returns 2. A selected command with no bound handler (a bare command group)
 * prints its own help page to @p out and returns 2. Otherwise the handler's
 * exit code is returned.
 *
 * @tparam Tree The declaration tree; must match @p handlers.
 * @tparam MaxDepth Selection path depth bound, defaulted from @p Tree.
 * @tparam MaxOptionOccurrences Option occurrence store capacity.
 * @tparam MaxPositionalOccurrences Positional occurrence store capacity.
 * @param handlers The dispatcher whose bound handlers execute commands.
 * @param arguments Borrowed argument tokens; caller-owned for the call.
 * @param out Destination for help pages.
 * @param err Destination for diagnostics.
 * @return The process exit code.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>,
                 std::size_t MaxOptionOccurrences = default_max_occurrences,
                 std::size_t MaxPositionalOccurrences = default_max_positional_occurrences>
auto run(dispatcher<Tree, MaxDepth, MaxOptionOccurrences, MaxPositionalOccurrences> const& handlers,
         borrowed_arguments const& arguments, std::ostream& out, std::ostream& err) -> int {
  auto const state = parse<Tree, MaxDepth, MaxOptionOccurrences, MaxPositionalOccurrences>(arguments);

  if (state.help_requested()) {
    out << help_for<Tree>(state.command_index()) << '\n';
    return 0;
  }
  if (state.failed()) {
    err << describe<Tree>(state.error()) << '\n';
    return 2;
  }

  auto const outcome = handlers.dispatch(state);
  if (!outcome) {
    std::size_t const index =
        outcome.error().command_index_ == npos ? 0 : outcome.error().command_index_;
    out << help_for<Tree>(index) << '\n';
    return 2;
  }
  return *outcome;
}

/**
 * @brief The `main()`-shaped overload: adapt `argc`/`argv` and run.
 * @tparam Tree The declaration tree; must match @p handlers.
 * @param handlers The dispatcher whose bound handlers execute commands.
 * @param argc Standard argument count.
 * @param argv Standard argument vector; caller-owned for the call.
 * @param out Destination for help pages; defaults to stdout.
 * @param err Destination for diagnostics; defaults to stderr.
 * @return The process exit code.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>,
                 std::size_t MaxOptionOccurrences = default_max_occurrences,
                 std::size_t MaxPositionalOccurrences = default_max_positional_occurrences>
auto run(dispatcher<Tree, MaxDepth, MaxOptionOccurrences, MaxPositionalOccurrences> const& handlers,
         int argc, char const* const* argv, std::ostream& out = std::cout,
         std::ostream& err = std::cerr) -> int {
  return run<Tree, MaxDepth, MaxOptionOccurrences, MaxPositionalOccurrences>(
      handlers, borrowed_arguments::from_process(argc, argv), out, err);
}

} // namespace etc::argpcli
