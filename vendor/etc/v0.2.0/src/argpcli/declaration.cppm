export module etc.argpcli:declaration;

import :names;
import std;

// ---------------------------------------------------------------------------
// Production declaration vocabulary
//
// This partition is the core of the public declaration API. It models a whole
// command-line interface as one immutable, constant-evaluable *structural*
// value: a command tree authored root-to-leaf, stored in fixed-capacity buffers
// and fixed arrays, and passed into later APIs as an `auto` non-type template
// parameter.
//
// The shape is frozen by ADR 0005 (accepted): the tree is authored as ordinary
// constant-evaluated values (no owning `std::string`/`std::string_view` or
// `std::tuple` members), nodes live in pre-order navigated by a parent index,
// and capacities follow the Q804 two-tier model. ADR 0002 (stack-only runtime)
// and ADR 0001 (modules-only C++23) require the whole vocabulary to be
// compile-time/value-only with no dynamic allocation; capacity exhaustion is a
// hard error or a flagged condition, never a silent truncation.
//
// Names reuse the `:names` partition unchanged: every stored string is a
// @ref etc::argpcli::fixed_string dimensioned by `capacities::max_text`, the name
// grammar predicates decide well-formedness, and the pre-order command layout is
// navigated by the generalized @ref etc::argpcli::depth_of / @ref etc::argpcli::derive_path
// derivations, which accept any @ref etc::argpcli::path_navigable node (a command
// node included).
//
// Scope of this partition is the *vocabulary*: the node types, the capacity
// profile, and the authoring helpers. Semantic `consteval` validation (grammar,
// uniqueness, positional ordering, action/type consistency, constraint and
// completion coherence) lives in the sibling `:validation` partition; the
// derived pre-order table remains later work; command-specific typed-result
// derivation lives in the sibling `:result` partition. Storage-capacity integrity
// (node-count and text overflow) is surfaced
// here, because the "never silent truncation" invariant is a property of the
// storage itself rather than of semantic validation: text overflow is reported
// by @ref etc::argpcli::overflowed and total-node overflow is a hard error raised by
// the authoring helpers with a rule-specific marker.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

// ---------------------------------------------------------------------------
// Capacity profile (Q804 two tiers)
// ---------------------------------------------------------------------------

/**
 * @brief The fixed-capacity storage profile that dimensions a declaration tree.
 *
 * Every field bounds one structural array so the whole tree can live in
 * immutable, constant-evaluated storage with no owning containers. The defaults
 * form the simple-tier profile used when no override is supplied; the advanced
 * tier overrides individual fields with designated initializers (for example
 * `capacities{.max_options_ = 12}`) and threads the result as the leading
 * template argument of every node type and authoring helper.
 */
export struct capacities {
  /** @brief Maximum stored length, in bytes, of any declaration string. */
  std::size_t max_text_ = 32;
  /** @brief Maximum aliases attached to a single command or option. */
  std::size_t max_aliases_ = 4;
  /** @brief Maximum declared completion candidates for one argument. */
  std::size_t max_candidates_ = 8;
  /** @brief Maximum options declared directly on one command. */
  std::size_t max_options_ = 8;
  /** @brief Maximum positionals declared directly on one command. */
  std::size_t max_positionals_ = 4;
  /** @brief Maximum member references in one constraint group. */
  std::size_t max_group_members_ = 8;
  /** @brief Maximum constraint groups declared on one command. */
  std::size_t max_constraints_ = 4;
  /** @brief Maximum direct subcommands of one command. */
  std::size_t max_children_ = 8;
  /** @brief Maximum commands in a single declaration tree. */
  std::size_t max_nodes_ = 32;

  /**
   * @brief Compare two capacity profiles field by field.
   * @return True when every bound is identical.
   */
  constexpr auto operator==(capacities const&) const -> bool = default;
};

/** @brief The simple-tier capacity profile used when no override is supplied. */
export inline constexpr capacities default_capacities{};

/**
 * @brief The sentinel short-option value meaning "this option has no short name".
 */
export inline constexpr char no_short_name = '\0';

/**
 * @brief The sentinel delimiter value meaning "this option's values are not split".
 */
export inline constexpr char no_delimiter = '\0';

/**
 * @brief An optional inclusive integer bound stored as a structural value.
 *
 * Backs the declarative range constraints of integer-kinded options and
 * positionals. The bound is authored as a plain integer (`.minimum_ = 1`,
 * `.maximum_ = 65535`) and stored in both 64-bit domains so the consuming
 * value kind reads its own: a @ref value_kind::signed_integer argument reads
 * @ref signed_, a @ref value_kind::unsigned_integer argument reads
 * @ref unsigned_. A default-constructed bound is absent. The construction
 * flags record when the authored value cannot live in one of the domains
 * (a negative bound, or one above the signed maximum), so the `:validation`
 * predicates reject a bound the argument's own domain cannot express instead
 * of silently reinterpreting it.
 */
export struct integer_bound {
  /** @brief Whether a bound was declared at all. */
  bool present_{false};
  /** @brief True when the authored value was negative (unrepresentable for unsigned kinds). */
  bool negative_{false};
  /** @brief True when the authored value exceeded the signed maximum (unrepresentable for signed kinds). */
  bool oversized_{false};
  /** @brief The bound read by signed-integer arguments. */
  std::int64_t signed_{};
  /** @brief The bound read by unsigned-integer arguments. */
  std::uint64_t unsigned_{};

  /** @brief Declare no bound. */
  constexpr integer_bound() = default;

  /**
   * @brief Declare an inclusive bound from a signed integer.
   * @param value The bound in the argument's own value domain.
   */
  template <std::signed_integral value_t>
  constexpr integer_bound(value_t value)
      : present_{true}, negative_{value < 0}, signed_{value},
        unsigned_{static_cast<std::uint64_t>(value)} {
  }

  /**
   * @brief Declare an inclusive bound from an unsigned integer.
   * @param value The bound in the argument's own value domain.
   */
  template <std::unsigned_integral value_t>
    requires(!std::same_as<value_t, bool>)
  constexpr integer_bound(value_t value)
      : present_{true},
        oversized_{value > static_cast<std::make_unsigned_t<std::int64_t>>(
                               std::numeric_limits<std::int64_t>::max())},
        signed_{static_cast<std::int64_t>(value)}, unsigned_{value} {
  }

  /**
   * @brief Whether a bound was declared.
   * @return True when this value carries a bound.
   */
  [[nodiscard]] constexpr auto present() const -> bool {
    return present_;
  }

  /**
   * @brief Compare two bounds by their contents.
   * @return True when presence, flags, and both stored domains match.
   */
  constexpr auto operator==(integer_bound const&) const -> bool = default;
};

// ---------------------------------------------------------------------------
// Scalar metadata enumerations
// ---------------------------------------------------------------------------

/**
 * @brief The scalar category a value-bearing argument converts into.
 *
 * Mirrors the product-spec value policies: booleans, signed and unsigned
 * integers, floating point, borrowed text, and a declared choice set.
 */
export enum class value_kind {
  boolean,          ///< A boolean flag or explicit true/false value.
  signed_integer,   ///< A signed integral value.
  unsigned_integer, ///< An unsigned integral value.
  floating,         ///< A floating-point value.
  text,             ///< Borrowed text with no further interpretation.
  choice            ///< A member of a declared, closed candidate set.
};

/**
 * @brief The operation performed when an option occurrence is parsed.
 *
 * The closed initial set fixed by the technical specification: store the value,
 * append to a bounded list, count occurrences, or set a boolean true/false.
 */
export enum class option_action {
  set,      ///< Replace the stored value with the parsed value.
  append,   ///< Append the parsed value to bounded repeated storage.
  count,    ///< Increment a bounded occurrence counter (for example `-vvv`).
  set_true, ///< Store boolean true on occurrence.
  set_false ///< Store boolean false on occurrence.
};

/**
 * @brief Whether and how a declaration appears in generated surfaces.
 */
export enum class visibility {
  visible,   ///< Shown in help, completion, and reference output.
  hidden,    ///< Parseable but omitted from generated surfaces.
  deprecated ///< Parseable and shown with a deprecation notice.
};

/**
 * @brief The source used to complete a value-bearing argument.
 *
 * The static sources are declared inline; `dynamic` reserves a named provider
 * identity for the future dynamic-completion protocol.
 */
export enum class completion_kind {
  none,          ///< No value completion is offered.
  choices,       ///< The declared closed choice set.
  static_values, ///< A declared list of static candidates.
  files,         ///< File-name hints supplied by the shell.
  directories,   ///< Directory-name hints supplied by the shell.
  dynamic        ///< A reserved, named dynamic provider identity.
};

/**
 * @brief The relationship a constraint group imposes on its member options.
 */
export enum class constraint_kind {
  mutual_exclusion, ///< At most one member may be present.
  at_least_one,     ///< At least one member must be present.
  exactly_one       ///< Exactly one member must be present.
};

// ---------------------------------------------------------------------------
// Structural collections
// ---------------------------------------------------------------------------

/**
 * @brief A fixed-capacity, structural list of declaration strings.
 *
 * Backs alias lists, completion candidate lists, and constraint member lists.
 * Only the first @ref count_ items are logically present; the remainder stay
 * default-constructed so defaulted equality compares logical contents.
 *
 * @tparam Caps Capacity profile dimensioning each stored string.
 * @tparam Capacity Maximum number of items the list can hold.
 */
export template <capacities Caps, std::size_t Capacity>
struct text_list {
  /** @brief Item storage; only the first @ref count_ entries are valid. */
  std::array<fixed_string<Caps.max_text_>, Capacity> items_{};
  /** @brief Number of valid items. */
  std::size_t count_{};

  /**
   * @brief Report the number of logically stored items.
   * @return The item count.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Report whether the list holds no items.
   * @return True when empty.
   */
  [[nodiscard]] constexpr auto empty() const -> bool {
    return count_ == 0;
  }

  /**
   * @brief Access one stored item.
   * @param index Zero-based position; must be less than @ref count_.
   * @return The stored string at @p index.
   */
  [[nodiscard]] constexpr auto operator[](std::size_t index) const
      -> fixed_string<Caps.max_text_> const& {
    return items_.at(index);
  }

  /**
   * @brief Compare two same-shaped lists by their logical contents.
   * @return True when both hold identical items in order.
   */
  constexpr auto operator==(text_list const&) const -> bool = default;
};

// ---------------------------------------------------------------------------
// Declaration node values
// ---------------------------------------------------------------------------

/**
 * @brief Completion metadata stored as a structural value.
 *
 * The declaration side of completion: it records the completion source and any
 * static candidates or reserved dynamic-provider identity. The completion engine
 * that consumes this metadata is a later milestone.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct completion {
  /** @brief The completion source category. */
  completion_kind kind_{completion_kind::none};
  /**
   * @brief Reserved, stable provider identity for @ref completion_kind::dynamic.
   *
   * Populated only for the reserved dynamic kind and empty otherwise. It names a
   * future dynamic provider without implementing one; well-formedness is a
   * @ref etc::argpcli::valid_completion_providers concern.
   */
  fixed_string<Caps.max_text_> provider_{};
  /** @brief Static candidates for choice or static-value completion. */
  text_list<Caps, Caps.max_candidates_> candidates_{};

  /**
   * @brief Compare two completion descriptors by their contents.
   * @return True when kind, provider, and candidates match.
   */
  constexpr auto operator==(completion const&) const -> bool = default;
};

/**
 * @brief A value-oriented option declaration.
 *
 * Authored with designated initializers through @ref opt, so a call names each
 * field and every field carries a default. Data members precede the comparison
 * per the project layout convention.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct option_node {
  /** @brief Canonical long option name, including the `--` prefix. */
  fixed_string<Caps.max_text_> long_name_{};
  /** @brief Optional short option name, or @ref no_short_name when absent. */
  char short_name_{no_short_name};
  /** @brief Short help description. */
  fixed_string<Caps.max_text_> description_{};
  /** @brief Scalar value category. */
  value_kind value_{value_kind::boolean};
  /** @brief Occurrence action. */
  option_action action_{option_action::set};
  /** @brief Generated-surface visibility. */
  visibility visibility_{visibility::visible};
  /** @brief Whether the option must be supplied. */
  bool required_{false};
  /**
   * @brief Whether the canonical `--no-<name>` spelling is generated.
   *
   * Negation is opt-in and applies only to boolean `set` and `set_true`
   * options. It is derived from the canonical long name, never from aliases.
   */
  bool negatable_{false};
  /** @brief Rendered default value; empty means no declared default. */
  fixed_string<Caps.max_text_> default_value_{};
  /**
   * @brief Environment variable consulted when the option is absent; empty
   *        means none.
   *
   * After a clean token walk, an option with zero occurrences whose named
   * variable is set synthesizes one occurrence from the variable's value,
   * before required-enforcement and defaults. Precedence is therefore
   * flag > environment > default. For a value-taking action the variable's
   * text is the occurrence value (and splits like any occurrence when
   * @ref value_delimiter_ is declared); for the valueless boolean actions the
   * variable's presence counts as one occurrence and its text is ignored.
   */
  fixed_string<Caps.max_text_> environment_name_{};
  /**
   * @brief Delimiter splitting one occurrence value into several appended
   *        values, or @ref no_delimiter (the default) for no splitting.
   *
   * Meaningful only on @ref option_action::append options (the `:validation`
   * predicate @ref etc::argpcli::coherent_delimiters rejects any other pairing).
   * Empty segments are skipped, so `a,,b` appends two values and an empty
   * occurrence value appends none.
   */
  char value_delimiter_{no_delimiter};
  /**
   * @brief Optional inclusive lower bound for integer value kinds.
   *
   * Enforced during typed conversion against the option's own domain
   * (@ref value_kind::signed_integer reads the signed bound,
   * @ref value_kind::unsigned_integer the unsigned one); a violation is a
   * structured out-of-range action error naming the declaration and the
   * permitted range. `minimum_ = 1` expresses "positive".
   */
  integer_bound minimum_{};
  /** @brief Optional inclusive upper bound for integer value kinds; see @ref minimum_. */
  integer_bound maximum_{};
  /** @brief Alternate long spellings for the option. */
  text_list<Caps, Caps.max_aliases_> aliases_{};
  /** @brief Value-completion metadata. */
  completion<Caps> completion_{};

  /**
   * @brief Compare two option declarations by their contents.
   * @return True when every field matches.
   */
  constexpr auto operator==(option_node const&) const -> bool = default;
};

/**
 * @brief A value-oriented positional declaration.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct positional_node {
  /** @brief Positional display name. */
  fixed_string<Caps.max_text_> name_{};
  /** @brief Short help description. */
  fixed_string<Caps.max_text_> description_{};
  /** @brief Scalar value category. */
  value_kind value_{value_kind::text};
  /** @brief Whether at least one value is required. */
  bool required_{true};
  /** @brief Maximum accepted occurrences; greater than one is repeated. */
  std::size_t maximum_count_{1};
  /**
   * @brief Optional inclusive lower bound for integer value kinds.
   *
   * Enforced during typed conversion exactly like the option-side
   * @ref option_node::minimum_: the positional's own domain is read and a
   * violation is a structured out-of-range action error.
   */
  integer_bound minimum_{};
  /** @brief Optional inclusive upper bound for integer value kinds; see @ref minimum_. */
  integer_bound maximum_{};
  /** @brief Value-completion metadata. */
  completion<Caps> completion_{};

  /**
   * @brief Compare two positional declarations by their contents.
   * @return True when every field matches.
   */
  constexpr auto operator==(positional_node const&) const -> bool = default;
};

/**
 * @brief A constraint-group declaration stored as data.
 *
 * Records the relationship and the member options it references by long name.
 * Enforcement is a later milestone; this vocabulary only stores the metadata.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct constraint_node {
  /** @brief The relationship imposed on the member options. */
  constraint_kind kind_{constraint_kind::mutual_exclusion};
  /** @brief Optional group name for diagnostics and reference output. */
  fixed_string<Caps.max_text_> name_{};
  /** @brief Long names of the options the constraint governs. */
  text_list<Caps, Caps.max_group_members_> members_{};

  /**
   * @brief Compare two constraint declarations by their contents.
   * @return True when kind, name, and members match.
   */
  constexpr auto operator==(constraint_node const&) const -> bool = default;
};

/**
 * @brief A command declaration node in a flattened, pre-order tree.
 *
 * Options, positionals, and constraints are stored inline as fixed arrays plus
 * counts. The parent relationship is the only structural link: @ref parent_
 * indexes the enclosing command, or is @ref npos for the root. Because a node's
 * subtree is not a contiguous span in a multi-level pre-order layout, no child
 * range is stored; derivations navigate upward through @ref parent_. The node
 * therefore satisfies @ref path_navigable and can be handed directly to
 * @ref depth_of and @ref derive_path.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct command_node {
  /** @brief Canonical command name. */
  fixed_string<Caps.max_text_> name_{};
  /** @brief Short one-line summary. */
  fixed_string<Caps.max_text_> summary_{};
  /** @brief Optional longer description. */
  fixed_string<Caps.max_text_> description_{};
  /** @brief Alternate command spellings. */
  text_list<Caps, Caps.max_aliases_> aliases_{};
  /** @brief Local option storage; only the first @ref option_count_ are valid. */
  std::array<option_node<Caps>, Caps.max_options_> options_{};
  /** @brief Number of valid local options. */
  std::size_t option_count_{};
  /** @brief Local positional storage; only the first @ref positional_count_ are valid. */
  std::array<positional_node<Caps>, Caps.max_positionals_> positionals_{};
  /** @brief Number of valid local positionals. */
  std::size_t positional_count_{};
  /** @brief Constraint storage; only the first @ref constraint_count_ are valid. */
  std::array<constraint_node<Caps>, Caps.max_constraints_> constraints_{};
  /** @brief Number of valid constraints. */
  std::size_t constraint_count_{};
  /** @brief Index of the enclosing command, or @ref npos for the root. */
  std::size_t parent_{npos};

  /**
   * @brief Compare two command nodes by their contents.
   * @return True when every field matches.
   */
  constexpr auto operator==(command_node const&) const -> bool = default;
};

/**
 * @brief A whole declaration tree as one structural value.
 *
 * Nodes are stored in pre-order (each parent before its subtree, siblings in
 * declaration order) with each node recording only its parent index, so the
 * value is simultaneously the canonical source and the flat traversal table an
 * `auto` non-type template parameter navigates.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct command_tree {
  /** @brief Pre-order node storage; only the first @ref count_ are valid. */
  std::array<command_node<Caps>, Caps.max_nodes_> nodes_{};
  /** @brief Number of valid nodes. */
  std::size_t count_{};

  /**
   * @brief Report the number of commands in the tree.
   * @return The node count.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Compare two same-profile trees by their nodes.
   * @return True when both hold identical nodes in order.
   */
  constexpr auto operator==(command_tree const&) const -> bool = default;
};

// ---------------------------------------------------------------------------
// Authoring collections
// ---------------------------------------------------------------------------

/** @brief A homogeneous, fixed-capacity option collection produced by @ref options. */
export template <capacities Caps = default_capacities>
struct option_set {
  /** @brief Collected options; only the first @ref count_ are valid. */
  std::array<option_node<Caps>, Caps.max_options_> items_{};
  /** @brief Number of collected options. */
  std::size_t count_{};
};

/** @brief A homogeneous, fixed-capacity positional collection produced by @ref positionals. */
export template <capacities Caps = default_capacities>
struct positional_set {
  /** @brief Collected positionals; only the first @ref count_ are valid. */
  std::array<positional_node<Caps>, Caps.max_positionals_> items_{};
  /** @brief Number of collected positionals. */
  std::size_t count_{};
};

/** @brief A homogeneous, fixed-capacity constraint collection produced by @ref constraints. */
export template <capacities Caps = default_capacities>
struct constraint_set {
  /** @brief Collected constraints; only the first @ref count_ are valid. */
  std::array<constraint_node<Caps>, Caps.max_constraints_> items_{};
  /** @brief Number of collected constraints. */
  std::size_t count_{};
};

/**
 * @brief A pre-order forest of already-flattened subcommand subtrees.
 *
 * Threading one forest value (rather than an array of full trees) through the
 * builder keeps the transient authoring footprint close to a single tree.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct forest {
  /** @brief Concatenated child nodes; only the first @ref count_ are valid. */
  std::array<command_node<Caps>, Caps.max_nodes_> nodes_{};
  /** @brief Number of valid nodes. */
  std::size_t count_{};
};

/**
 * @brief The designated-initializer authoring shape for one command.
 *
 * Passed to @ref cmd. Every field defaults, so a leaf command is authored as
 * `cmd({.name_ = "run", .summary_ = "Run a target"})` and nested commands add
 * options, positionals, constraints, and a subcommand forest by name.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct command_spec {
  /** @brief Canonical command name. */
  fixed_string<Caps.max_text_> name_{};
  /** @brief Short one-line summary. */
  fixed_string<Caps.max_text_> summary_{};
  /** @brief Optional longer description. */
  fixed_string<Caps.max_text_> description_{};
  /** @brief Command aliases (see @ref command_aliases). */
  text_list<Caps, Caps.max_aliases_> aliases_{};
  /** @brief Local options (see @ref options). */
  option_set<Caps> options_{};
  /** @brief Local positionals (see @ref positionals). */
  positional_set<Caps> positionals_{};
  /** @brief Constraint groups (see @ref constraints). */
  constraint_set<Caps> constraints_{};
  /** @brief Direct subcommand forest (see @ref cmds). */
  forest<Caps> cmds_{};
};

// ---------------------------------------------------------------------------
// Alias helpers (role-specific)
//
// Command aliases and option aliases share a stored representation but have
// distinct spellings so the author's intent is explicit at the call site and a
// misplacement reads wrong rather than silently changing meaning. This replaces
// the prototype's single position-dependent `aliases()` helper.
// ---------------------------------------------------------------------------

namespace detail {

template <capacities Caps, std::size_t Capacity, typename... Values>
consteval auto make_text_list(Values... values) -> text_list<Caps, Capacity> {
  static_assert(sizeof...(Values) <= Capacity, "argpcli declaration: too many list entries");
  text_list<Caps, Capacity> result{};
  (void)((result.items_.at(result.count_++) = fixed_string<Caps.max_text_>{values}), ...);
  return result;
}

} // namespace detail

/**
 * @brief Build a command's alias list.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values String-like alias types.
 * @param values Alternate command spellings.
 * @return A fixed-capacity alias list; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto command_aliases(Values... values) -> text_list<Caps, Caps.max_aliases_> {
  static_assert(sizeof...(Values) <= Caps.max_aliases_, "argpcli declaration: too many aliases");
  return detail::make_text_list<Caps, Caps.max_aliases_>(values...);
}

/**
 * @brief Build an option's alias list.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values String-like alias types.
 * @param values Alternate long spellings.
 * @return A fixed-capacity alias list; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto option_aliases(Values... values) -> text_list<Caps, Caps.max_aliases_> {
  static_assert(sizeof...(Values) <= Caps.max_aliases_, "argpcli declaration: too many aliases");
  return detail::make_text_list<Caps, Caps.max_aliases_>(values...);
}

/**
 * @brief Build a constraint group's member-reference list.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values String-like long-name types.
 * @param values Member option long names.
 * @return A fixed-capacity member list; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto members(Values... values) -> text_list<Caps, Caps.max_group_members_> {
  static_assert(sizeof...(Values) <= Caps.max_group_members_,
                "argpcli declaration: too many group members");
  return detail::make_text_list<Caps, Caps.max_group_members_>(values...);
}

// ---------------------------------------------------------------------------
// Completion helpers
// ---------------------------------------------------------------------------

/**
 * @brief Completion metadata for an argument that offers no completion.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @return A `none`-kind descriptor.
 */
export template <capacities Caps = default_capacities>
consteval auto no_completion() -> completion<Caps> {
  return {};
}

/**
 * @brief Completion metadata for a declared closed choice set.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values Candidate string types.
 * @param values Choice candidates.
 * @return A `choices`-kind descriptor; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto choice_completion(Values... values) -> completion<Caps> {
  static_assert(sizeof...(Values) <= Caps.max_candidates_,
                "argpcli declaration: too many candidates");
  return {.kind_ = completion_kind::choices,
          .provider_ = {},
          .candidates_ = detail::make_text_list<Caps, Caps.max_candidates_>(values...)};
}

/**
 * @brief Completion metadata for a declared list of static candidates.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values Candidate string types.
 * @param values Static candidates.
 * @return A `static_values`-kind descriptor; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto static_completion(Values... values) -> completion<Caps> {
  static_assert(sizeof...(Values) <= Caps.max_candidates_,
                "argpcli declaration: too many candidates");
  return {.kind_ = completion_kind::static_values,
          .provider_ = {},
          .candidates_ = detail::make_text_list<Caps, Caps.max_candidates_>(values...)};
}

/**
 * @brief Completion metadata delegated to the shell's file discovery.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @return A `files`-kind descriptor.
 */
export template <capacities Caps = default_capacities>
consteval auto file_completion() -> completion<Caps> {
  return {.kind_ = completion_kind::files, .provider_ = {}, .candidates_ = {}};
}

/**
 * @brief Completion metadata delegated to the shell's directory discovery.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @return A `directories`-kind descriptor.
 */
export template <capacities Caps = default_capacities>
consteval auto directory_completion() -> completion<Caps> {
  return {.kind_ = completion_kind::directories, .provider_ = {}, .candidates_ = {}};
}

/**
 * @brief Reserved metadata for a future dynamic completion provider.
 *
 * The declaration reserves a stable identity for a dynamic completion provider
 * but implements no provider and no request/response protocol: both are
 * milestone-6 work (roadmap slug `dynamic-completion-design`, open question
 * 806). Only the identity is stored, as declaration data. The reserved identity
 * must be a well-formed provider name (@ref etc::argpcli::is_completion_provider);
 * the @ref etc::argpcli::valid_completion_providers validator rejects a malformed one
 * at declaration time. This helper performs no I/O and resolves no provider.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param provider Stable, reserved provider identity.
 * @return A `dynamic`-kind descriptor naming the reserved provider.
 */
export template <capacities Caps = default_capacities>
consteval auto dynamic_completion(std::string_view provider) -> completion<Caps> {
  return {.kind_ = completion_kind::dynamic,
          .provider_ = fixed_string<Caps.max_text_>{provider},
          .candidates_ = {}};
}

// ---------------------------------------------------------------------------
// Node authoring helpers
//
// `opt`, `pos`, and `constraint` are the sanctioned authoring verbs named by
// ADR 0005. Each takes its node as a designated-initializer aggregate whose
// fields all carry defaults, so the common case is concise and a transposed
// value_kind/action/visibility cannot be written: every field is named and the
// compiler checks its type. `std::type_identity_t` keeps the capacity profile a
// non-deduced context so the braced initializer targets the profile's node type.
// ---------------------------------------------------------------------------

/**
 * @brief Author one option declaration from a designated-initializer aggregate.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param node The option fields, named and defaulted.
 * @return The option declaration value.
 */
export template <capacities Caps = default_capacities>
consteval auto opt(std::type_identity_t<option_node<Caps>> node) -> option_node<Caps> {
  return node;
}

/**
 * @brief Author one positional declaration from a designated-initializer aggregate.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param node The positional fields, named and defaulted.
 * @return The positional declaration value.
 */
export template <capacities Caps = default_capacities>
consteval auto pos(std::type_identity_t<positional_node<Caps>> node) -> positional_node<Caps> {
  return node;
}

/**
 * @brief Author one constraint group from a designated-initializer aggregate.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param node The constraint fields, named and defaulted.
 * @return The constraint declaration value.
 */
export template <capacities Caps = default_capacities>
consteval auto constraint(std::type_identity_t<constraint_node<Caps>> node)
    -> constraint_node<Caps> {
  return node;
}

/**
 * @brief Collect the options declared directly on a command.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Options Option value types.
 * @param declared_options Option values from @ref opt.
 * @return A fixed-capacity option collection; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Options>
consteval auto options(Options... declared_options) -> option_set<Caps> {
  static_assert(sizeof...(Options) <= Caps.max_options_, "argpcli declaration: too many options");
  option_set<Caps> result{};
  (void)((result.items_.at(result.count_++) = declared_options), ...);
  return result;
}

/**
 * @brief Collect the positionals declared directly on a command.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Positionals Positional value types.
 * @param declared_positionals Positional values from @ref pos.
 * @return A fixed-capacity positional collection; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Positionals>
consteval auto positionals(Positionals... declared_positionals) -> positional_set<Caps> {
  static_assert(sizeof...(Positionals) <= Caps.max_positionals_,
                "argpcli declaration: too many positionals");
  positional_set<Caps> result{};
  (void)((result.items_.at(result.count_++) = declared_positionals), ...);
  return result;
}

/**
 * @brief Collect the constraint groups declared on a command.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Constraints Constraint value types.
 * @param declared_constraints Constraint values from @ref constraint.
 * @return A fixed-capacity constraint collection; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Constraints>
consteval auto constraints(Constraints... declared_constraints) -> constraint_set<Caps> {
  static_assert(sizeof...(Constraints) <= Caps.max_constraints_,
                "argpcli declaration: too many constraints");
  constraint_set<Caps> result{};
  (void)((result.items_.at(result.count_++) = declared_constraints), ...);
  return result;
}

namespace detail {

consteval auto offset_index(std::size_t index, std::size_t base) -> std::size_t {
  return index == npos ? npos : index + base;
}

// Reserve the next pre-order node slot, rejecting total-descendant overflow with
// a rule-specific marker. Without this guard the `std::array::at` write below
// would still fail constant evaluation on overflow, but only with the generic
// library "array::at" out-of-range diagnostic; throwing here surfaces the same
// `argpcli declaration: ...` marker family as every other capacity gate so the
// "never a silent truncation" invariant reports which limit was exceeded. The
// throw is only ever reached when the tree exceeds `max_nodes_`; a valid tree
// never evaluates it.
//
// Marker robustness caveat (unlike the `static_assert` capacity gates elsewhere
// in this partition): a `throw` in constant evaluation puts the marker text into
// the compiler diagnostic only via Clang's echoed caret source line, not into the
// diagnostic prose itself. It is therefore robust under the checked-in presets
// but would NOT be matched under `-fno-caret-diagnostics`. This is not expressible
// as a `static_assert` here because the flattened node count is a runtime value of
// the `consteval` walk, not a `sizeof...` pack the other gates static_assert on.
// The compile-fail gate `compile_fail_declaration_node_overflow` relies on the
// default caret behavior accordingly.
consteval auto reserve_node_slot(std::size_t count, std::size_t capacity) -> std::size_t {
  if (count >= capacity) {
    throw "argpcli declaration: too many nodes";
  }
  return count;
}

template <capacities Caps>
consteval auto append_subtree(forest<Caps>& accumulator, command_tree<Caps> const& child) -> void {
  auto const base = accumulator.count_;
  for (std::size_t index = 0; index < child.count_; ++index) {
    auto node = child.nodes_.at(index);
    node.parent_ = detail::offset_index(node.parent_, base);
    accumulator.nodes_.at(detail::reserve_node_slot(accumulator.count_++, Caps.max_nodes_)) = node;
  }
}

} // namespace detail

/**
 * @brief Assemble a forest from already-built subcommand trees.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Commands Subtree value types (each a @ref command_tree).
 * @param children Child subtrees in declaration order.
 * @return A pre-order forest concatenating each child's nodes; overflow of the
 *         direct-child count is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Commands>
consteval auto cmds(Commands... children) -> forest<Caps> {
  static_assert(sizeof...(Commands) <= Caps.max_children_,
                "argpcli declaration: too many subcommands");
  forest<Caps> result{};
  (detail::append_subtree(result, children), ...);
  return result;
}

/**
 * @brief Author a command and flatten its whole subtree into one value.
 *
 * The root command is emitted first, then each already-flattened child node with
 * its parent index offset into the combined layout, preserving the pre-order,
 * parent-indexed representation the rest of the API navigates.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param spec The command fields, named and defaulted (see @ref command_spec).
 * @return The command and its subtree as one structural value.
 */
export template <capacities Caps = default_capacities>
consteval auto cmd(std::type_identity_t<command_spec<Caps>> spec) -> command_tree<Caps> {
  command_tree<Caps> result{};

  command_node<Caps> root{};
  root.name_ = spec.name_;
  root.summary_ = spec.summary_;
  root.description_ = spec.description_;
  root.aliases_ = spec.aliases_;
  root.options_ = spec.options_.items_;
  root.option_count_ = spec.options_.count_;
  root.positionals_ = spec.positionals_.items_;
  root.positional_count_ = spec.positionals_.count_;
  root.constraints_ = spec.constraints_.items_;
  root.constraint_count_ = spec.constraints_.count_;
  root.parent_ = npos;
  result.nodes_.at(detail::reserve_node_slot(result.count_++, Caps.max_nodes_)) = root;

  for (std::size_t index = 0; index < spec.cmds_.count_; ++index) {
    auto node = spec.cmds_.nodes_.at(index);
    node.parent_ = node.parent_ == npos ? 0 : node.parent_ + 1;
    result.nodes_.at(detail::reserve_node_slot(result.count_++, Caps.max_nodes_)) = node;
  }

  return result;
}

// ---------------------------------------------------------------------------
// Per-tree advanced-tier alias
//
// The advanced tier otherwise repeats the explicit `<caps>` argument on every
// nested helper. `declaration_profile` binds the profile once: an author writes
// `using cli = etc::argpcli::declaration_profile<my_caps>;` and then `cli::cmd(...)`,
// `cli::options(cli::opt(...))`, `cli::cmds()`, and so on, with the
// profile threaded through every call and no per-call `<caps>` repetition. Empty
// collections (a leaf command's `cli::positionals()`) still know their profile,
// which plain deduction could not recover.
// ---------------------------------------------------------------------------

/**
 * @brief A per-tree binding of the advanced-tier capacity profile.
 *
 * Every member mirrors a free authoring helper with @p Caps already applied, so
 * an advanced-tier tree is authored without repeating the profile argument.
 *
 * @tparam Caps The explicit capacity profile bound to every member.
 */
export template <capacities Caps>
struct declaration_profile {
  /**
   * @brief Author an option; see @ref etc::argpcli::opt.
   * @param node The option fields, named and defaulted.
   * @return The option declaration value.
   */
  static consteval auto opt(std::type_identity_t<option_node<Caps>> node) -> option_node<Caps> {
    return etc::argpcli::opt<Caps>(node);
  }

  /**
   * @brief Author a positional; see @ref etc::argpcli::pos.
   * @param node The positional fields, named and defaulted.
   * @return The positional declaration value.
   */
  static consteval auto pos(std::type_identity_t<positional_node<Caps>> node)
      -> positional_node<Caps> {
    return etc::argpcli::pos<Caps>(node);
  }

  /**
   * @brief Author a constraint group; see @ref etc::argpcli::constraint.
   * @param node The constraint fields, named and defaulted.
   * @return The constraint declaration value.
   */
  static consteval auto constraint(std::type_identity_t<constraint_node<Caps>> node)
      -> constraint_node<Caps> {
    return etc::argpcli::constraint<Caps>(node);
  }

  /**
   * @brief Collect options; see @ref etc::argpcli::options.
   * @tparam Options Option value types.
   * @param declared_options Option values.
   * @return A fixed-capacity option collection.
   */
  template <typename... Options>
  static consteval auto options(Options... declared_options) -> option_set<Caps> {
    return etc::argpcli::options<Caps>(declared_options...);
  }

  /**
   * @brief Collect positionals; see @ref etc::argpcli::positionals.
   * @tparam Positionals Positional value types.
   * @param declared_positionals Positional values.
   * @return A fixed-capacity positional collection.
   */
  template <typename... Positionals>
  static consteval auto positionals(Positionals... declared_positionals) -> positional_set<Caps> {
    return etc::argpcli::positionals<Caps>(declared_positionals...);
  }

  /**
   * @brief Collect constraints; see @ref etc::argpcli::constraints.
   * @tparam Constraints Constraint value types.
   * @param declared_constraints Constraint values.
   * @return A fixed-capacity constraint collection.
   */
  template <typename... Constraints>
  static consteval auto constraints(Constraints... declared_constraints) -> constraint_set<Caps> {
    return etc::argpcli::constraints<Caps>(declared_constraints...);
  }

  /**
   * @brief Assemble a subcommand forest; see @ref etc::argpcli::cmds.
   * @tparam Commands Subtree value types.
   * @param children Child subtrees.
   * @return A pre-order forest of the children.
   */
  template <typename... Commands>
  static consteval auto cmds(Commands... children) -> forest<Caps> {
    return etc::argpcli::cmds<Caps>(children...);
  }

  /**
   * @brief Build a command alias list; see @ref etc::argpcli::command_aliases.
   * @tparam Values Alias string types.
   * @param values Alternate command spellings.
   * @return A fixed-capacity alias list.
   */
  template <typename... Values>
  static consteval auto command_aliases(Values... values) -> text_list<Caps, Caps.max_aliases_> {
    return etc::argpcli::command_aliases<Caps>(values...);
  }

  /**
   * @brief Build an option alias list; see @ref etc::argpcli::option_aliases.
   * @tparam Values Alias string types.
   * @param values Alternate long spellings.
   * @return A fixed-capacity alias list.
   */
  template <typename... Values>
  static consteval auto option_aliases(Values... values) -> text_list<Caps, Caps.max_aliases_> {
    return etc::argpcli::option_aliases<Caps>(values...);
  }

  /**
   * @brief Build a constraint member list; see @ref etc::argpcli::members.
   * @tparam Values Long-name string types.
   * @param values Member option long names.
   * @return A fixed-capacity member list.
   */
  template <typename... Values>
  static consteval auto members(Values... values) -> text_list<Caps, Caps.max_group_members_> {
    return etc::argpcli::members<Caps>(values...);
  }

  /**
   * @brief No-completion metadata; see @ref etc::argpcli::no_completion.
   * @return A `none`-kind descriptor.
   */
  static consteval auto no_completion() -> completion<Caps> {
    return etc::argpcli::no_completion<Caps>();
  }

  /**
   * @brief Choice completion metadata; see @ref etc::argpcli::choice_completion.
   * @tparam Values Candidate string types.
   * @param values Choice candidates.
   * @return A `choices`-kind descriptor.
   */
  template <typename... Values>
  static consteval auto choice_completion(Values... values) -> completion<Caps> {
    return etc::argpcli::choice_completion<Caps>(values...);
  }

  /**
   * @brief Static-candidate completion metadata; see @ref etc::argpcli::static_completion.
   * @tparam Values Candidate string types.
   * @param values Static candidates.
   * @return A `static_values`-kind descriptor.
   */
  template <typename... Values>
  static consteval auto static_completion(Values... values) -> completion<Caps> {
    return etc::argpcli::static_completion<Caps>(values...);
  }

  /**
   * @brief File completion metadata; see @ref etc::argpcli::file_completion.
   * @return A `files`-kind descriptor.
   */
  static consteval auto file_completion() -> completion<Caps> {
    return etc::argpcli::file_completion<Caps>();
  }

  /**
   * @brief Directory completion metadata; see @ref etc::argpcli::directory_completion.
   * @return A `directories`-kind descriptor.
   */
  static consteval auto directory_completion() -> completion<Caps> {
    return etc::argpcli::directory_completion<Caps>();
  }

  /**
   * @brief Dynamic completion metadata; see @ref etc::argpcli::dynamic_completion.
   * @param provider Stable provider identity.
   * @return A `dynamic`-kind descriptor naming the provider.
   */
  static consteval auto dynamic_completion(std::string_view provider) -> completion<Caps> {
    return etc::argpcli::dynamic_completion<Caps>(provider);
  }

  /**
   * @brief Author a command tree; see @ref etc::argpcli::cmd.
   * @param spec The command fields, named and defaulted.
   * @return The command and its subtree as one structural value.
   */
  static consteval auto cmd(std::type_identity_t<command_spec<Caps>> spec) -> command_tree<Caps> {
    return etc::argpcli::cmd<Caps>(spec);
  }
};

// ---------------------------------------------------------------------------
// Storage-capacity integrity
//
// Semantic validation (grammar, uniqueness, positional ordering, action/type
// consistency, constraint and completion coherence) is a later milestone. The
// one integrity property the vocabulary owns here is that no stored string was
// silently truncated: a source longer than `max_text` records an overflow flag,
// and this query surfaces it so a `static_assert` can reject the tree with a
// stable marker instead of shipping a truncated declaration.
// ---------------------------------------------------------------------------

namespace detail {

template <capacities Caps, std::size_t Capacity>
consteval auto any_overflow(text_list<Caps, Capacity> const& list) -> bool {
  for (std::size_t index = 0; index < list.count_; ++index) {
    if (list.items_.at(index).overflowed()) {
      return true;
    }
  }
  return false;
}

template <capacities Caps>
consteval auto any_overflow(completion<Caps> const& metadata) -> bool {
  return metadata.provider_.overflowed() || detail::any_overflow(metadata.candidates_);
}

} // namespace detail

/**
 * @brief Report whether any stored string in a tree overflowed its `max_text`.
 *
 * A storage-integrity query, not a semantic validator: it detects the "silent
 * truncation" the invariants forbid. A tree that overflows should be rejected at
 * declaration time with `static_assert(!etc::argpcli::overflowed(tree), "...")`.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree The declaration tree to inspect.
 * @return True when at least one command, option, positional, constraint,
 *         alias, or completion string exceeded `max_text` and was truncated.
 */
export template <capacities Caps>
consteval auto overflowed(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    if (command.name_.overflowed() || command.summary_.overflowed() ||
        command.description_.overflowed() || detail::any_overflow(command.aliases_)) {
      return true;
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.long_name_.overflowed() || option.description_.overflowed() ||
          option.default_value_.overflowed() || detail::any_overflow(option.aliases_) ||
          detail::any_overflow(option.completion_)) {
        return true;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (positional.name_.overflowed() || positional.description_.overflowed() ||
          detail::any_overflow(positional.completion_)) {
        return true;
      }
    }
    for (std::size_t index = 0; index < command.constraint_count_; ++index) {
      auto const& group = command.constraints_.at(index);
      if (group.name_.overflowed() || detail::any_overflow(group.members_)) {
        return true;
      }
    }
  }
  return false;
}

} // namespace etc::argpcli
