export module etc.argpcli:validation;

import :names;
import :declaration;
import std;

// ---------------------------------------------------------------------------
// Semantic declaration validation
//
// This partition is the `consteval` validation stage of the constant-evaluation
// pipeline (tech-spec "Constant-evaluation pipeline / Validation"): it accepts a
// declaration tree that is already storage-integral (see @ref etc::argpcli::overflowed
// in the `:declaration` partition) and decides whether it is *semantically* well
// formed. Every rule is one `consteval` predicate returning a plain `bool`, and
// @ref etc::argpcli::valid is their conjunction. A caller rejects a malformed tree at
// declaration time with a rule-specific marker, for example
// `static_assert(etc::argpcli::unique_long_option_names(tree),
//                "argpcli declaration: duplicate option name")`.
//
// Splitting one predicate per rule (rather than a single monolithic checker) is
// what lets a compile-fail fixture pin a stable, rule-specific diagnostic marker:
// one rule <-> one predicate <-> one fixture <-> one marker. The predicates reuse
// the `:names` grammar (@ref etc::argpcli::is_command_name and friends) unchanged, so
// the grammar has a single definition shared by name/path validation and tree
// validation.
//
// ADR 0002 (stack-only runtime) and ADR 0001 (modules-only C++23) require this
// whole stage to be compile-time and value-only: every predicate is `consteval`,
// every scratch buffer is a fixed-size `std::array` dimensioned by the tree's
// capacity profile, and nothing here allocates.
//
// Rules the specification leaves silent are resolved conservatively and marked
// with a "Conservative:" note on the predicate. Rules that cannot be expressed
// against the current vocabulary (for example the `--no-*` negation opt-in, which
// is a milestone-3 field that does not exist yet) are noted as deferred on the
// nearest related predicate.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

namespace detail {

// True when a stored short-option slot is either the "no short name" sentinel or
// a grammatically valid single-letter short name.
constexpr auto short_name_ok(char short_name) -> bool {
  return short_name == no_short_name || is_short_option_name(short_name);
}

// Decide whether a completion descriptor is internally consistent for its kind,
// independent of the argument it annotates. `choices`/`static_values` require a
// non-empty, unique, individually non-empty candidate set and no provider;
// `dynamic` requires a provider and no candidates; the remaining kinds carry
// neither candidates nor a provider.
template <capacities Caps>
consteval auto completion_kind_coherent(completion<Caps> const& metadata) -> bool {
  auto const has_provider = !metadata.provider_.empty();
  auto const& candidates = metadata.candidates_;
  if (metadata.kind_ == completion_kind::dynamic) {
    return has_provider && candidates.empty();
  }
  if (metadata.kind_ == completion_kind::choices ||
      metadata.kind_ == completion_kind::static_values) {
    if (candidates.empty() || has_provider) {
      return false;
    }
    for (std::size_t left = 0; left < candidates.size(); ++left) {
      if (candidates[left].empty()) {
        return false;
      }
      for (std::size_t right = left + 1; right < candidates.size(); ++right) {
        if (candidates[left] == candidates[right]) {
          return false;
        }
      }
    }
    return true;
  }
  // none, files, directories: no static payload of either form.
  return !has_provider && candidates.empty();
}

// Whether `value` names an existing choice candidate in `metadata`.
template <capacities Caps>
consteval auto is_declared_choice(completion<Caps> const& metadata,
                                  fixed_string<Caps.max_text_> const& value) -> bool {
  if (metadata.kind_ != completion_kind::choices) {
    return false;
  }
  for (std::size_t index = 0; index < metadata.candidates_.size(); ++index) {
    if (metadata.candidates_[index] == value) {
      return true;
    }
  }
  return false;
}

} // namespace detail

/**
 * @brief Verify every command, option, and positional name against the grammar.
 *
 * Each command name and command alias must satisfy @ref is_command_name, each
 * option long name and option alias must satisfy @ref is_long_option_name, each
 * present short name must satisfy @ref is_short_option_name (the
 * @ref no_short_name sentinel is allowed), and each positional name must satisfy
 * @ref is_positional_name. An over-long (overflowed) stored name fails the
 * grammar overloads and is therefore rejected here as well.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every stored name is well formed.
 */
export template <capacities Caps>
consteval auto valid_names(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    if (!is_command_name(command.name_)) {
      return false;
    }
    for (std::size_t index = 0; index < command.aliases_.size(); ++index) {
      if (!is_command_name(command.aliases_[index])) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (!is_long_option_name(option.long_name_) || !detail::short_name_ok(option.short_name_)) {
        return false;
      }
      for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
        if (!is_long_option_name(option.aliases_[alias])) {
          return false;
        }
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      if (!is_positional_name(command.positionals_.at(index).name_)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that a command's option long spellings and short names are
 *        unique.
 *
 * Every long spelling (each option's canonical long name together with its
 * aliases) must be distinct within a command, so an alias may not collide with a
 * canonical name, with another alias, or with another option's canonical name.
 * Every present short name must be distinct as well; the @ref no_short_name
 * sentinel is exempt because it denotes the absence of a short name.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no command declares a duplicate option long spelling or a
 *         duplicate short name.
 */
export template <capacities Caps>
consteval auto unique_long_option_names(command_tree<Caps> const& tree) -> bool {
  constexpr std::size_t spelling_capacity = Caps.max_options_ * (1 + Caps.max_aliases_);
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    std::array<fixed_string<Caps.max_text_>, spelling_capacity> spellings{};
    std::size_t spelling_count = 0;
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      spellings.at(spelling_count++) = option.long_name_;
      for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
        spellings.at(spelling_count++) = option.aliases_[alias];
      }
    }
    for (std::size_t left = 0; left < spelling_count; ++left) {
      for (std::size_t right = left + 1; right < spelling_count; ++right) {
        if (spellings.at(left) == spellings.at(right)) {
          return false;
        }
      }
    }
    for (std::size_t left = 0; left < command.option_count_; ++left) {
      auto const short_left = command.options_.at(left).short_name_;
      if (short_left == no_short_name) {
        continue;
      }
      for (std::size_t right = left + 1; right < command.option_count_; ++right) {
        if (short_left == command.options_.at(right).short_name_) {
          return false;
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that visible option spellings do not collide along any
 *        invocation path.
 *
 * Product-spec ("Compile-time validation") requires that visible long and short
 * options not collide along an invocation path, and ADR 0006 fixes that as a
 * declare-once model: an inherited option is declared at a single ancestor and
 * resolved upward, never redeclared or shadowed at a descendant. This predicate
 * walks each command's ancestry through @ref command_node::parent_ and rejects a
 * command that declares an option whose long spelling (canonical name or a long
 * alias) or short name is already declared by an option on an ancestor along
 * its path to the root.
 *
 * Scope note: the rule governs every *parseable* option regardless of
 * visibility. Hidden and deprecated options still resolve during parsing, so a
 * hidden ancestor spelling redeclared by a visible descendant would silently
 * shadow — exactly the child-wins precedence ADR 0006 forbids. Same-command
 * duplicate spellings are the separate concern of
 * @ref unique_long_option_names; this predicate is exclusively cross-level.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no option spelling collides across levels along any
 *         root-to-command path.
 */
export template <capacities Caps>
consteval auto unique_path_option_names(command_tree<Caps> const& tree) -> bool {
  auto long_matches = [](option_node<Caps> const& option, std::string_view spelling) {
    if (option.long_name_.view() == spelling) {
      return true;
    }
    for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
      if (option.aliases_[alias].view() == spelling) {
        return true;
      }
    }
    return false;
  };
  auto generated_matches = [](option_node<Caps> const& option, std::string_view spelling) {
    auto const canonical = option.long_name_.view();
    return option.negatable_ && canonical.starts_with("--") && spelling.starts_with("--no-") &&
           spelling.substr(5) == canonical.substr(2);
  };
  // Whether an option on `lower` shares a long spelling or short name with an
  // option on `upper` (an ancestor), visibility notwithstanding.
  auto collides = [&](command_node<Caps> const& lower, command_node<Caps> const& upper) {
    for (std::size_t low = 0; low < lower.option_count_; ++low) {
      auto const& descendant = lower.options_.at(low);
      for (std::size_t high = 0; high < upper.option_count_; ++high) {
        auto const& ancestor = upper.options_.at(high);
        if (descendant.short_name_ != no_short_name &&
            descendant.short_name_ == ancestor.short_name_) {
          return true;
        }
        if (long_matches(ancestor, descendant.long_name_.view())) {
          return true;
        }
        if (generated_matches(ancestor, descendant.long_name_.view()) ||
            generated_matches(descendant, ancestor.long_name_.view())) {
          return true;
        }
        for (std::size_t alias = 0; alias < descendant.aliases_.size(); ++alias) {
          if (long_matches(ancestor, descendant.aliases_[alias].view()) ||
              generated_matches(ancestor, descendant.aliases_[alias].view())) {
            return true;
          }
        }
        for (std::size_t alias = 0; alias < ancestor.aliases_.size(); ++alias) {
          if (generated_matches(descendant, ancestor.aliases_[alias].view())) {
            return true;
          }
        }
      }
    }
    return false;
  };
  for (std::size_t node = 0; node < tree.count_; ++node) {
    std::size_t ancestor = tree.nodes_.at(node).parent_;
    while (ancestor != npos) {
      if (collides(tree.nodes_.at(node), tree.nodes_.at(ancestor))) {
        return false;
      }
      ancestor = tree.nodes_.at(ancestor).parent_;
    }
  }
  return true;
}

/**
 * @brief Verify that sibling command names and their aliases do not collide.
 *
 * Among commands that share a parent, every command spelling (each command's
 * canonical name together with its aliases) must be distinct, so a sibling name
 * may not collide with another sibling's name or alias, an alias may not repeat
 * within a command's own list, and an alias may not equal its own command name.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when sibling command spellings are all distinct.
 */
export template <capacities Caps>
consteval auto unique_command_names(command_tree<Caps> const& tree) -> bool {
  auto spellings_of = [](command_node<Caps> const& command) {
    std::array<fixed_string<Caps.max_text_>, 1 + Caps.max_aliases_> spellings{};
    std::size_t count = 0;
    spellings.at(count++) = command.name_;
    for (std::size_t index = 0; index < command.aliases_.size(); ++index) {
      spellings.at(count++) = command.aliases_[index];
    }
    return std::pair{spellings, count};
  };
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const [own, own_count] = spellings_of(tree.nodes_.at(node));
    for (std::size_t left = 0; left < own_count; ++left) {
      for (std::size_t right = left + 1; right < own_count; ++right) {
        if (own.at(left) == own.at(right)) {
          return false;
        }
      }
    }
  }
  for (std::size_t left = 0; left < tree.count_; ++left) {
    for (std::size_t right = left + 1; right < tree.count_; ++right) {
      if (tree.nodes_.at(left).parent_ != tree.nodes_.at(right).parent_) {
        continue;
      }
      auto const [left_spellings, left_count] = spellings_of(tree.nodes_.at(left));
      auto const [right_spellings, right_count] = spellings_of(tree.nodes_.at(right));
      for (std::size_t i = 0; i < left_count; ++i) {
        for (std::size_t j = 0; j < right_count; ++j) {
          if (left_spellings.at(i) == right_spellings.at(j)) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that option visibility is coherent with requiredness.
 *
 * Conservative: the specification enumerates @ref visibility as exactly one of
 * visible, hidden, or deprecated and does not define a disallowed combination,
 * so this predicate rejects the one representable-but-incoherent case — a
 * @ref option_node::required_ option that is @ref visibility::hidden. A required
 * option the user must supply cannot also be absent from every generated
 * surface. Deprecated-and-required is permitted because deprecated declarations
 * are still shown.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no required option is hidden.
 */
export template <capacities Caps>
consteval auto coherent_visibility(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.required_ && option.visibility_ == visibility::hidden) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that positional arguments are ordered unambiguously.
 *
 * Within each command no required positional may follow an optional one, nothing
 * may follow a variadic positional (a @ref positional_node::maximum_count_
 * greater than one), which also enforces at most one variadic tail, and every
 * positional must accept at least one occurrence (a `maximum_count_` of zero is
 * degenerate).
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every command's positionals are ordered and bounded.
 */
export template <capacities Caps>
consteval auto ordered_positionals(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    auto optional_seen = false;
    auto variadic_seen = false;
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (positional.maximum_count_ == 0 || variadic_seen ||
          (positional.required_ && optional_seen)) {
        return false;
      }
      optional_seen = optional_seen || !positional.required_;
      variadic_seen = positional.maximum_count_ > 1;
    }
  }
  return true;
}

/**
 * @brief Verify that option actions agree with their value kind.
 *
 * The @ref option_action::count, @ref option_action::set_true, and
 * @ref option_action::set_false actions carry no parsed value, so they require a
 * @ref value_kind::boolean option.
 *
 * @note The `append` action stores into bounded repeated result storage whose
 *       capacity is a result-derivation concern (roadmap slug `repeated-defaults`);
 *       the declaration vocabulary has no per-option repetition field yet, so the
 *       "append requires repetition capacity" rule is deferred to that milestone.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every boolean-only action accompanies a boolean value kind.
 */
export template <capacities Caps>
consteval auto coherent_actions(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      auto const boolean_action = option.action_ == option_action::count ||
                                  option.action_ == option_action::set_true ||
                                  option.action_ == option_action::set_false;
      if (boolean_action && option.value_ != value_kind::boolean) {
        return false;
      }
      if (option.negatable_) {
        auto const canonical = option.long_name_.view();
        auto const compatible_action =
            option.action_ == option_action::set || option.action_ == option_action::set_true;
        if (option.value_ != value_kind::boolean || !compatible_action ||
            !canonical.starts_with("--") || canonical.size() + 3 > Caps.max_text_) {
          return false;
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that declared option defaults are coherent.
 *
 * A boolean-action option (@ref option_action::count, @ref option_action::set_true,
 * or @ref option_action::set_false) determines its own value, so it must carry no
 * rendered default. A @ref value_kind::choice option with a declared default must
 * name a member of its own choice set.
 *
 * Conservative: broader value-kind/default conversion coherence (for example that
 * a signed-integer default parses as an integer) depends on the runtime
 * converters introduced with roadmap slug `builtin-conversion` and is deferred to
 * that milestone; this predicate enforces only the two structurally checkable
 * rules.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every declared default is coherent.
 */
export template <capacities Caps>
consteval auto coherent_defaults(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      auto const boolean_action = option.action_ == option_action::count ||
                                  option.action_ == option_action::set_true ||
                                  option.action_ == option_action::set_false;
      if (boolean_action && !option.default_value_.empty()) {
        return false;
      }
      if (option.value_ == value_kind::choice && !option.default_value_.empty() &&
          !detail::is_declared_choice(option.completion_, option.default_value_)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that every constraint group references declared options.
 *
 * Within each command every constraint group must name at least one member, its
 * members must be distinct, and each member must resolve to the canonical long
 * name of an option declared on the same command.
 *
 * Conservative: a mutual-exclusion group with a single member is permitted
 * (trivially satisfiable, not incoherent); the specification does not require a
 * minimum of two members.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every constraint group is non-empty, duplicate-free, and
 *         references only declared options.
 */
export template <capacities Caps>
consteval auto valid_constraints(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t group = 0; group < command.constraint_count_; ++group) {
      auto const& members = command.constraints_.at(group).members_;
      if (members.empty()) {
        return false;
      }
      for (std::size_t left = 0; left < members.size(); ++left) {
        for (std::size_t right = left + 1; right < members.size(); ++right) {
          if (members[left] == members[right]) {
            return false;
          }
        }
        auto resolved = false;
        for (std::size_t index = 0; index < command.option_count_; ++index) {
          if (command.options_.at(index).long_name_ == members[left]) {
            resolved = true;
            break;
          }
        }
        if (!resolved) {
          return false;
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that option and positional completion metadata is coherent.
 *
 * Every completion descriptor must be internally consistent for its kind
 * (`choices`/`static_values` carry a non-empty, unique, individually non-empty
 * candidate set and no provider; `dynamic` carries a provider and no candidates;
 * `none`/`files`/`directories` carry neither). In addition, an argument is a
 * @ref value_kind::choice value if and only if its completion is
 * @ref completion_kind::choices, so a choice argument must offer its closed
 * candidate set and a non-choice argument may not claim one.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every completion descriptor is coherent with its kind and
 *         its argument's value kind.
 */
export template <capacities Caps>
consteval auto coherent_completion(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (!detail::completion_kind_coherent(option.completion_)) {
        return false;
      }
      if ((option.value_ == value_kind::choice) !=
          (option.completion_.kind_ == completion_kind::choices)) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (!detail::completion_kind_coherent(positional.completion_)) {
        return false;
      }
      if ((positional.value_ == value_kind::choice) !=
          (positional.completion_.kind_ == completion_kind::choices)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that every reserved dynamic-completion provider identity is
 *        well formed.
 *
 * The declaration reserves a stable identity for a future dynamic completion
 * provider (tech-spec "Dynamic completion") without implementing the provider or
 * its request/response protocol, both deferred to milestone 6 (roadmap slug
 * `dynamic-completion-design`, open question 806). For that reserved identity to
 * remain stable across the eventual protocol, every @ref completion_kind::dynamic
 * descriptor's provider must satisfy the reserved-identity grammar
 * (@ref is_completion_provider). A completion of any other kind carries no
 * provider and is unaffected.
 *
 * This is a distinct rule from @ref coherent_completion, which only requires a
 * dynamic descriptor to carry a non-empty provider and no candidates; this
 * predicate additionally constrains the provider's spelling, so a non-empty but
 * malformed provider is rejected here with its own marker.
 *
 * @note The provider's runtime behavior, typing, and versioned wire protocol are
 *       intentionally out of scope for the v1 declaration; only the reserved
 *       identity is validated.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every reserved dynamic-provider identity is well formed.
 */
export template <capacities Caps>
consteval auto valid_completion_providers(command_tree<Caps> const& tree) -> bool {
  auto provider_ok = [](completion<Caps> const& metadata) {
    return metadata.kind_ != completion_kind::dynamic || is_completion_provider(metadata.provider_);
  };
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      if (!provider_ok(command.options_.at(index).completion_)) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      if (!provider_ok(command.positionals_.at(index).completion_)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that value delimiters appear only on append options.
 *
 * A @ref option_node::value_delimiter_ splits one occurrence value into
 * several appended values, so it is meaningful only under
 * @ref option_action::append; on any other action a declared delimiter would
 * either be ignored silently or change a single value's meaning. Options
 * leaving the field at @ref no_delimiter are unaffected.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every declared delimiter accompanies an append action.
 */
export template <capacities Caps>
consteval auto coherent_delimiters(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.value_delimiter_ != no_delimiter && option.action_ != option_action::append) {
        return false;
      }
    }
  }
  return true;
}

namespace detail {

// Whether a declared bound pair is coherent for one argument's value kind:
// bounds may only accompany the integer kinds, and each present bound must be
// expressible in that kind's own domain (no negative bound on an unsigned
// argument, no above-signed-maximum bound on a signed one).
consteval auto range_kind_coherent(value_kind kind, integer_bound const& minimum,
                                   integer_bound const& maximum) -> bool {
  if (!minimum.present_ && !maximum.present_) {
    return true;
  }
  if (kind == value_kind::signed_integer) {
    return !minimum.oversized_ && !maximum.oversized_;
  }
  if (kind == value_kind::unsigned_integer) {
    return !minimum.negative_ && !maximum.negative_;
  }
  return false;
}

// Whether a declared bound pair is non-empty in the value kind's own domain.
// Only consulted for pairs `range_kind_coherent` already accepted.
consteval auto range_ordered(value_kind kind, integer_bound const& minimum,
                             integer_bound const& maximum) -> bool {
  if (!minimum.present_ || !maximum.present_) {
    return true;
  }
  if (kind == value_kind::signed_integer) {
    return minimum.signed_ <= maximum.signed_;
  }
  if (kind == value_kind::unsigned_integer) {
    return minimum.unsigned_ <= maximum.unsigned_;
  }
  return true;
}

} // namespace detail

/**
 * @brief Verify that integer range constraints fit their argument's value kind.
 *
 * A @ref option_node::minimum_ / @ref option_node::maximum_ pair (and the
 * positional equivalents) may only be declared on
 * @ref value_kind::signed_integer or @ref value_kind::unsigned_integer
 * arguments, and each present bound must be expressible in that kind's own
 * 64-bit domain: an unsigned argument rejects a negative bound, a signed one
 * rejects a bound above the signed maximum. Text, choice, boolean, and
 * floating arguments carry no range vocabulary.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every declared bound sits on an integer argument and lives
 *         in its domain.
 */
export template <capacities Caps>
consteval auto coherent_ranges(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (!detail::range_kind_coherent(option.value_, option.minimum_, option.maximum_)) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (!detail::range_kind_coherent(positional.value_, positional.minimum_,
                                       positional.maximum_)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that no integer range constraint is empty.
 *
 * When an argument declares both bounds, the minimum must not exceed the
 * maximum in the argument's own domain — an empty range could never accept a
 * value, so every supplied occurrence (and any default) would fail; that is a
 * declaration mistake, not a runtime condition. Single-ended and absent
 * ranges are always ordered.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every two-ended range contains at least one value.
 */
export template <capacities Caps>
consteval auto ordered_ranges(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (!detail::range_ordered(option.value_, option.minimum_, option.maximum_)) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (!detail::range_ordered(positional.value_, positional.minimum_, positional.maximum_)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that synthesized names do not collide with declared names.
 *
 * The parser synthesizes a canonical `--no-<name>` negation for options whose
 * declarations opt in. This predicate temporarily remains conservative and
 * reserves that spelling for every boolean option; task 5017 owns narrowing the
 * reservation to @ref option_node::negatable_. Runtime generation itself is
 * strictly opt-in.
 *
 * @note This conservative reservation can reject a boolean option beside a
 *       literal `--no-*` declaration even when negation is disabled. It is safe
 *       but intentionally stricter than the runtime grammar until task 5017.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no reserved negation collides with a declared option name.
 */
export template <capacities Caps>
consteval auto distinct_generated_names(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.value_ != value_kind::boolean) {
        continue;
      }
      auto const canonical = option.long_name_.view();
      if (!canonical.starts_with("--")) {
        continue;
      }
      auto const core = canonical.substr(2);
      auto collides = [core](std::string_view spelling) {
        return spelling.starts_with("--no-") && spelling.substr(5) == core;
      };
      for (std::size_t other = 0; other < command.option_count_; ++other) {
        auto const& candidate = command.options_.at(other);
        if (collides(candidate.long_name_.view())) {
          return false;
        }
        for (std::size_t alias = 0; alias < candidate.aliases_.size(); ++alias) {
          if (collides(candidate.aliases_[alias].view())) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

/**
 * @brief Validate every semantic invariant of a declaration tree.
 *
 * The conjunction of the storage-integrity query @ref overflowed (negated) and
 * every semantic predicate in this partition: names, option-name and
 * command-name uniqueness, cross-level visible-option-spelling uniqueness along
 * each invocation path, visibility, positional ordering, action and default
 * coherence, delimiter and integer-range coherence, constraint references,
 * completion coherence, reserved dynamic-provider identity, and generated-name
 * distinctness. A representative
 * declaration asserts this once; a malformed one asserts the specific violated
 * predicate to pin its rule-specific marker.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to validate.
 * @return True when the tree satisfies every declaration invariant.
 */
export template <capacities Caps>
consteval auto valid(command_tree<Caps> const& tree) -> bool {
  return !overflowed(tree) && valid_names(tree) && unique_long_option_names(tree) &&
         unique_path_option_names(tree) && unique_command_names(tree) &&
         coherent_visibility(tree) && ordered_positionals(tree) && coherent_actions(tree) &&
         coherent_defaults(tree) && coherent_delimiters(tree) && coherent_ranges(tree) &&
         ordered_ranges(tree) && valid_constraints(tree) && coherent_completion(tree) &&
         valid_completion_providers(tree) && distinct_generated_names(tree);
}

} // namespace etc::argpcli
