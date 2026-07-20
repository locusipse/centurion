export module etc.argpcli:complete;

import :declaration;
import :input;
import :names;
import :option_grammar;
import :parser;
import std;

// ---------------------------------------------------------------------------
// Runtime completion queries over the declaration tree
//
// Interactive consumers (a REPL's tab handler, a shell completion script)
// need one question answered: given the tokens typed so far and the partial
// word under the cursor, what could come next? The declaration tree already
// stores everything required — subcommand names and aliases, option spellings,
// declared choice and static-value candidates, file/directory hints, and
// reserved dynamic-provider identities — so the query is a bounded walk over
// static data. Every returned view aliases the tree's own storage (the NTTP
// template-parameter object, which has static storage duration), so a result
// outlives any input and performs no allocation.
//
// Query shape: the typed tokens select a command exactly as parsing would
// (canonical names and aliases both descend); the partial word then decides
// the context — an option value when the preceding token or an attached
// `--name=` form names a value-bearing option, option spellings when it is
// option-shaped, and subcommand names otherwise. Prefix filtering uses the
// partial verbatim; an empty partial matches everything, which is exactly the
// REPL "list what can come next" gesture.
//
// The candidate store is fixed-capacity. Exceeding it sets `overflowed_`
// rather than silently dropping candidates (the no-silent-truncation
// invariant); a consumer needing more raises the capacity template argument.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

/** @brief Default candidate capacity of a completion result. */
export inline constexpr std::size_t default_completion_capacity = 32;

/**
 * @brief What kind of token the completion candidates would complete.
 */
export enum class completion_context {
  none,        ///< Nothing to complete (empty tree or no applicable context).
  commands,    ///< Subcommand spellings of the selected command.
  options,     ///< Option spellings available at the selected command.
  option_value ///< A value for one identified value-bearing option.
};

/**
 * @brief Where the completion candidates come from.
 */
export enum class completion_provider {
  none,        ///< No candidates apply.
  names,       ///< The candidates stored in this result.
  files,       ///< The consumer should offer file names.
  directories, ///< The consumer should offer directory names.
  dynamic      ///< The consumer should invoke the named dynamic provider.
};

/**
 * @brief The bounded outcome of one completion query.
 *
 * Candidate views alias the declaration tree's static storage and never the
 * query's tokens, so the result may outlive both. Only the first @ref count_
 * items are valid; @ref overflowed_ reports candidates dropped for capacity.
 *
 * @tparam Capacity Maximum stored candidates.
 */
export template <std::size_t Capacity = default_completion_capacity>
struct completion_result {
  /** @brief What the candidates would complete. */
  completion_context context_{completion_context::none};
  /** @brief Where candidates come from; names means @ref items_. */
  completion_provider provider_{completion_provider::none};
  /** @brief Reserved dynamic-provider identity when @ref provider_ is dynamic. */
  std::string_view provider_name_{};
  /** @brief Candidate storage; only the first @ref count_ are valid. */
  std::array<std::string_view, Capacity> items_{};
  /** @brief Number of stored candidates. */
  std::size_t count_{};
  /** @brief Whether candidates were dropped because storage filled. */
  bool overflowed_{false};

  /**
   * @brief Report the number of stored candidates.
   * @return The candidate count.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Report whether the result holds no candidates.
   * @return True when empty.
   */
  [[nodiscard]] constexpr auto empty() const -> bool {
    return count_ == 0;
  }

  /**
   * @brief Access one stored candidate.
   * @param index Zero-based position; must be less than @ref count_.
   * @return The candidate spelling.
   */
  [[nodiscard]] constexpr auto operator[](std::size_t index) const -> std::string_view {
    return items_.at(index);
  }

  /**
   * @brief View the stored candidates.
   * @return The populated candidate prefix.
   */
  [[nodiscard]] constexpr auto items() const -> std::span<std::string_view const> {
    return {items_.data(), count_};
  }
};

namespace detail {

template <std::size_t Capacity>
constexpr void add_candidate(completion_result<Capacity>& result, std::string_view candidate,
                             std::string_view prefix) {
  if (!candidate.starts_with(prefix)) {
    return;
  }
  if (result.count_ == Capacity) {
    result.overflowed_ = true;
    return;
  }
  result.items_[result.count_++] = candidate;
}

// Locate an option by long spelling or single short character at the selected
// command or any ancestor (inherited options complete like local ones). Returns
// {command index, option index} or {npos, npos}.
template <auto Tree>
constexpr auto find_completable_option(std::size_t command_index, std::string_view spelling)
    -> std::pair<std::size_t, std::size_t> {
  bool const short_shaped =
      spelling.size() == 2 && spelling[0] == '-' && spelling[1] != '-';
  for (std::size_t node = command_index; node != npos; node = Tree.nodes_[node].parent_) {
    auto const& command = Tree.nodes_[node];
    std::size_t const found = short_shaped ? find_short_option(command, spelling[1])
                                           : find_long_option(command, spelling);
    if (found != npos) {
      return {node, found};
    }
  }
  return {npos, npos};
}

// Fill value candidates for one identified option from its declared completion
// metadata.
template <auto Tree, std::size_t Capacity>
constexpr void complete_option_value(completion_result<Capacity>& result,
                                     std::size_t command_index, std::size_t option_index,
                                     std::string_view prefix) {
  auto const& metadata = Tree.nodes_[command_index].options_[option_index].completion_;
  result.context_ = completion_context::option_value;
  switch (metadata.kind_) {
  case completion_kind::choices:
  case completion_kind::static_values:
    result.provider_ = completion_provider::names;
    for (std::size_t candidate = 0; candidate < metadata.candidates_.size(); ++candidate) {
      add_candidate(result, metadata.candidates_[candidate].view(), prefix);
    }
    break;
  case completion_kind::files:
    result.provider_ = completion_provider::files;
    break;
  case completion_kind::directories:
    result.provider_ = completion_provider::directories;
    break;
  case completion_kind::dynamic:
    result.provider_ = completion_provider::dynamic;
    result.provider_name_ = metadata.provider_.view();
    break;
  case completion_kind::none:
    result.provider_ = completion_provider::none;
    break;
  }
}

} // namespace detail

/**
 * @brief Compute what could complete the partial word after the typed tokens.
 *
 * The typed tokens walk the command tree exactly as parsing would; the partial
 * word then selects the context. In precedence order: an attached
 * `--name=prefix` form or a preceding value-bearing option token completes
 * that option's declared value candidates; an option-shaped partial completes
 * the visible option spellings (canonical long names and long aliases, local
 * and inherited) of the selected command; anything else completes the selected
 * command's direct subcommand spellings (canonical names and aliases). An
 * empty partial lists every candidate for the context.
 *
 * The command path is resolved with the parser's own walk, so completion and
 * parsing agree about which tokens are options and how many tokens each
 * consumes: a recognized option typed before the subcommand (with its value) is
 * consumed and selection continues past it, so subcommands are still offered
 * after `tool --config-dir X <TAB>`. Selection closes at the first word naming
 * no child; once such an operand is typed no later word can select a
 * subcommand, so none is suggested. Option and value contexts still apply at
 * the command reached so far. A typed `--` terminator ends all
 * declaration-driven completion: what follows is positional.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter.
 * @tparam Capacity Maximum stored candidates; overflow is flagged, not silent.
 * @param tokens The fully typed tokens preceding the word under the cursor.
 * @param partial The word under the cursor; may be empty.
 * @return The bounded completion result; views alias the tree's static
 *         storage. Performs no dynamic allocation.
 */
export template <auto Tree, std::size_t Capacity = default_completion_capacity>
[[nodiscard]] constexpr auto complete(borrowed_arguments const& tokens, std::string_view partial)
    -> completion_result<Capacity> {
  completion_result<Capacity> result{};
  if (Tree.size() == 0) {
    return result;
  }

  // A typed `--` terminator ends option recognition for good: everything after
  // it is positional, so no option or value context applies and there is nothing
  // declaration-driven left to offer. This is checked over the raw tokens BEFORE
  // the walk below, which consumes the terminator as the parser does.
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    if (tokens[index] == "--") {
      return result;
    }
  }

  argument_cursor cursor{tokens};

  // Resolve the command path the same way @ref parse does: recognized option
  // tokens are consumed (with their values) and selection continues past them,
  // so a global option typed before the subcommand does not stop the walk and
  // subcommands are still offered after it. The walk is the parser's own, so
  // completion and parsing cannot disagree about which tokens are options or
  // how many tokens each consumes. Selection closes at the first word that names
  // no child, exactly as it does when parsing.
  std::size_t selected = 0;
  bool selecting = true;
  (void)detail::walk_option_tokens<Tree, default_max_occurrences>(
      selected, cursor, [&](std::size_t, std::string_view token) {
        if (!selecting) {
          return false;
        }
        auto const child = detail::matching_child<Tree>(selected, token);
        if (child == npos) {
          selecting = false;
          return false;
        }
        selected = child;
        return true;
      });

  // Attached value form: `--name=prefix` completes the value after `=`. The
  // value gate is the grammar's own (option_takes_value, keyed on the
  // action), so boolean `set` options complete like any other value taker.
  if (partial.starts_with("--")) {
    if (auto const equals = partial.find('='); equals != std::string_view::npos) {
      auto const [command_index, option_index] =
          detail::find_completable_option<Tree>(selected, partial.substr(0, equals));
      if (command_index != npos &&
          option_takes_value(Tree.nodes_[command_index].options_[option_index].action_)) {
        detail::complete_option_value<Tree>(result, command_index, option_index,
                                            partial.substr(equals + 1));
      }
      return result;
    }
  }

  // Detached value form: the last typed token names a value-taking option.
  if (!tokens.empty()) {
    std::string_view const previous = tokens[tokens.size() - 1];
    if (previous.size() >= 2 && previous.starts_with('-') && previous != "--" &&
        previous.find('=') == std::string_view::npos) {
      auto const [command_index, option_index] =
          detail::find_completable_option<Tree>(selected, previous);
      if (command_index != npos &&
          option_takes_value(Tree.nodes_[command_index].options_[option_index].action_)) {
        detail::complete_option_value<Tree>(result, command_index, option_index, partial);
        return result;
      }
    }
  }

  // Option spellings: visible long names and long aliases, local then inherited.
  if (partial.starts_with('-')) {
    result.context_ = completion_context::options;
    result.provider_ = completion_provider::names;
    for (std::size_t node = selected; node != npos; node = Tree.nodes_[node].parent_) {
      auto const& command = Tree.nodes_[node];
      for (std::size_t option = 0; option < command.option_count_; ++option) {
        auto const& declared = command.options_[option];
        if (declared.visibility_ == visibility::hidden) {
          continue;
        }
        detail::add_candidate(result, declared.long_name_.view(), partial);
        for (std::size_t alias = 0; alias < declared.aliases_.size(); ++alias) {
          detail::add_candidate(result, declared.aliases_[alias].view(), partial);
        }
      }
    }
    return result;
  }

  // Subcommand spellings of the selected command — but only when the typed
  // tokens were consumed entirely by selection. Command selection is strictly
  // the first parse stage, so once any residual token exists (an option, a
  // positional), no later word can ever select a subcommand; offering one
  // would complete input the parser rejects.
  if (!cursor.exhausted()) {
    return result;
  }
  result.context_ = completion_context::commands;
  result.provider_ = completion_provider::names;
  for (std::size_t node = 0; node < Tree.count_; ++node) {
    auto const& command = Tree.nodes_[node];
    if (command.parent_ != selected) {
      continue;
    }
    detail::add_candidate(result, command.name_.view(), partial);
    for (std::size_t alias = 0; alias < command.aliases_.size(); ++alias) {
      detail::add_candidate(result, command.aliases_[alias].view(), partial);
    }
  }
  return result;
}

} // namespace etc::argpcli
