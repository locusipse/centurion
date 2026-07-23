export module etc.argpcli:parser;

import :names;
import :declaration;
import :input;
import std;

// ---------------------------------------------------------------------------
// Runtime command selection
//
// This partition is the second Milestone-2 (allocation-free parser core) stage:
// it consumes the borrowed input layer (`:input`) and the frozen declaration
// tree (`:declaration`) and produces the *matched command* — the deepest command
// node the argv tokens select — plus that node's canonical, alias-invariant path.
// It performs no option, positional, value, or typed-result parsing; those are
// later Milestone-2/3 tasks. A selection outcome is a value (@ref
// etc::argpcli::command_selection), never an exception, in keeping with tech-spec
// invariant 7 (parse failures are values).
//
// The design follows the tech-spec "Runtime parser / State machine": the walk is
// linear in token count times a bounded per-level lookup, keeps only a current
// command index and a token cursor, and never recurses proportionally to input.
// Two accepted invariants are load-bearing here:
//
//   * ADR 0002 (stack-only runtime): selection performs no dynamic allocation.
//     It walks the compile-time tree by index and compares borrowed
//     `std::string_view` tokens against fixed-string names; the only mutable
//     state is the caller's cursor and a fixed-size @ref etc::argpcli::command_path.
//   * ADR 0005 (hybrid declaration): the tree is threaded as an `auto` non-type
//     template parameter, so @ref etc::argpcli::select_command specializes on the
//     concrete tree *value*. The canonical path reuses the frozen pre-order,
//     parent-indexed model of the `:names` partition (the same parent-walk
//     @ref etc::argpcli::derive_path performs), so a runtime-selected node yields a
//     path identical to the one `derive_path` derives at compile time.
//
// Matching rule (deterministic; documented so later grammar work can build on
// it): from the current command, the next token is matched against each direct
// child. Canonical command names are tested first, in pre-order (declaration)
// order; command aliases are tested second, in child-then-alias declaration
// order. The first match wins, the cursor advances, and selection descends into
// that child. Because declaration validation (`:validation`) already enforces
// unique command names and distinct generated names, at most one child can match
// any token for a valid tree, so this ordering is a deterministic tie-breaker,
// not a semantic choice.
//
// Stop conditions (both normal, neither an error here): selection stops when the
// cursor is exhausted, or when the next token is not a subcommand of the current
// node (an option, `--`, a positional, or an unknown command). A leaf command
// invoked with its own arguments is the common second case. The reason is
// reported as a minimal, structured @ref etc::argpcli::selection_stop signal and the
// cursor is left at the first unconsumed token, so the later parse-error stage
// (roadmap slug `parse-errors`) can decide whether an unconsumed token is an
// error in context and format it. This partition never formats a diagnostic.
//
// Deferred: command-versus-positional precedence when a single token could
// satisfy either is a Milestone-4 grammar concern (roadmap slug
// `grammar-precedence`); here a token that is not a child command simply stops
// selection. Abbreviated or case-folded command names are likewise out of scope.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

namespace detail {

// The concrete command-node type carried by a declaration tree value threaded as
// a non-type template parameter. Used to size the canonical path result from the
// tree's own text capacity without a separate template argument.
template <auto Tree>
using selection_node = typename std::remove_cvref_t<decltype(Tree.nodes_)>::value_type;

// The text capacity of a selection tree's command names.
template <auto Tree>
inline constexpr std::size_t selection_capacity = node_name_capacity<selection_node<Tree>>;

// Find the direct child of @p parent that a token selects, or `npos` for none.
// Canonical names are tested first (pre-order), then aliases (child-then-alias
// order), so an exact command name always beats an alias. Walking the pre-order
// node table by parent index visits children in declaration order.
template <auto Tree>
[[nodiscard]] constexpr auto matching_child(std::size_t parent, std::string_view token)
    -> std::size_t {
  auto const count = Tree.size();
  for (std::size_t index = 0; index < count; ++index) {
    auto const& node = Tree.nodes_[index];
    if (node.parent_ == parent && node.name_.view() == token) {
      return index;
    }
  }
  for (std::size_t index = 0; index < count; ++index) {
    auto const& node = Tree.nodes_[index];
    if (node.parent_ != parent) {
      continue;
    }
    for (std::size_t alias = 0; alias < node.aliases_.size(); ++alias) {
      if (node.aliases_[alias].view() == token) {
        return index;
      }
    }
  }
  return npos;
}

// Derive a node's canonical, root-first path from the compile-time tree at
// runtime. Because @ref derive_path is `constexpr` (not `consteval`), the runtime
// selector reuses that single parent-walk directly instead of maintaining a
// parallel reimplementation, so the compile-time and runtime paths agree
// segment-for-segment by construction. A path deeper than @p MaxDepth is flagged
// rather than truncated, matching the declaration-side overflow contract; an
// index of `npos` (an empty tree) yields an empty path.
template <auto Tree, std::size_t MaxDepth>
[[nodiscard]] constexpr auto canonical_path(std::size_t index)
    -> command_path<selection_capacity<Tree>, MaxDepth> {
  return derive_path<MaxDepth>(Tree.nodes_, index);
}

// The number of path segments the deepest command in the tree needs: one per
// node from that command up to the root. Computed from the frozen pre-order
// table so a selection path capacity can be defaulted from the tree itself and
// can never silently under-size the deepest canonical path.
template <auto Tree>
[[nodiscard]] consteval auto tree_path_depth() -> std::size_t {
  std::size_t deepest = 0;
  for (std::size_t index = 0; index < Tree.size(); ++index) {
    std::size_t length = 0;
    std::size_t current = index;
    while (current != npos) {
      ++length;
      current = Tree.nodes_[current].parent_;
    }
    deepest = length > deepest ? length : deepest;
  }
  return deepest;
}

// The default selection-path depth for a tree: the larger of the simple-tier
// default and the tree's actual maximum depth, so a default-tier caller can
// never under-size the path, while a shallow tree keeps the simple-tier depth
// (and therefore the same `command_path` type the general `derive_path` default
// produces).
template <auto Tree>
inline constexpr std::size_t selection_path_depth = tree_path_depth<Tree>() > default_path_depth
                                                        ? tree_path_depth<Tree>()
                                                        : default_path_depth;

} // namespace detail

/**
 * @brief Why command selection stopped descending the tree.
 *
 * Both reasons are normal outcomes, not errors: a leaf command reached with the
 * cursor exhausted stops as @ref exhausted, and a command followed by its own
 * options or positionals stops as @ref non_command_token. The distinction is the
 * minimal, structured signal the later parse-error stage uses to decide whether
 * an unconsumed token is an error in the surrounding context; this layer formats
 * nothing.
 */
export enum class selection_stop {
  exhausted,         ///< No tokens remained; the selected command is final.
  non_command_token, ///< The next token is not a subcommand of the selected command.
};

/**
 * @brief The outcome of selecting a command from a token stream.
 *
 * A value type recording which pre-order node the tokens selected, its depth, why
 * the walk stopped, and the node's canonical, alias-invariant path. It owns no
 * runtime storage beyond a fixed-capacity @ref command_path and never references
 * the input tokens, so it is safe to copy and outlives the cursor. Data members
 * precede the accessors per the project layout convention.
 *
 * @tparam Capacity Character capacity of each stored path segment.
 * @tparam MaxDepth Maximum representable path depth.
 */
export template <std::size_t Capacity = default_name_capacity,
                 std::size_t MaxDepth = default_path_depth>
struct command_selection {
  /** @brief Pre-order index of the selected command, or @ref npos for an empty tree. */
  std::size_t index_{npos};
  /** @brief Depth of the selected command: zero for the root, one for its children. */
  std::size_t depth_{};
  /** @brief Why the walk stopped descending. */
  selection_stop stop_{selection_stop::exhausted};
  /** @brief The selected command's canonical, root-first path. */
  command_path<Capacity, MaxDepth> path_{};

  /**
   * @brief The pre-order index of the selected command.
   * @return The node index, or @ref npos when the tree held no commands.
   */
  [[nodiscard]] constexpr auto index() const -> std::size_t {
    return index_;
  }

  /**
   * @brief The depth of the selected command.
   * @return Zero for the root, one for a direct child, and so on.
   */
  [[nodiscard]] constexpr auto depth() const -> std::size_t {
    return depth_;
  }

  /**
   * @brief The reason selection stopped.
   * @return @ref selection_stop::exhausted or @ref selection_stop::non_command_token.
   */
  [[nodiscard]] constexpr auto stop() const -> selection_stop {
    return stop_;
  }

  /**
   * @brief Whether an unconsumed, non-command token remains at the cursor.
   * @return True when the walk stopped on a token that was not a subcommand.
   */
  [[nodiscard]] constexpr auto stopped_at_token() const -> bool {
    return stop_ == selection_stop::non_command_token;
  }

  /**
   * @brief The selected command's canonical path.
   * @return The root-first path; alias-invariant because it stores canonical
   *         names regardless of which spelling was typed.
   */
  [[nodiscard]] constexpr auto path() const -> command_path<Capacity, MaxDepth> const& {
    return path_;
  }

  /**
   * @brief Compare two selections by their contents.
   * @return True when index, depth, stop reason, and path all match.
   */
  constexpr auto operator==(command_selection const&) const -> bool = default;
};

/**
 * @brief Select the command a token stream names within a declaration tree.
 *
 * Starting at the root, the next cursor token is matched against the current
 * command's direct children — canonical names first, then aliases (see the
 * partition overview for the exact precedence). On a match the cursor advances
 * and selection descends; the walk stops when the cursor is exhausted or the next
 * token is not a subcommand. The returned @ref command_selection reports the
 * selected node index, its depth, why the walk stopped, and its canonical path,
 * which is identical whether a canonical name or an alias was typed at each level.
 *
 * On return the cursor is positioned at the first unconsumed token: for
 * @ref selection_stop::non_command_token that token is the one that stopped the
 * walk (available through the cursor for the later parse-error and option stages),
 * and for @ref selection_stop::exhausted the cursor is exhausted. A next token
 * that is not a subcommand is not an error here; classifying it is deferred to the
 * parse-error stage.
 *
 * @note This is the *stage-local* selector: it stops at the first token that is
 *       not a subcommand, including an option token. The composed
 *       @ref parse instead consumes recognized options (with their values) and
 *       keeps descending, so a global option may precede its subcommand there.
 *       Reach for this function only when driving the stages explicitly.
 *
 * @tparam Tree The declaration tree value, threaded as a non-type template
 *         parameter (ADR 0005). Its command names and aliases are matched.
 * @tparam MaxDepth Maximum representable path depth. Defaults to the larger of the
 *         simple-tier depth and @p Tree's own deepest command path, so a default
 *         caller can never under-size the canonical path. A `static_assert`
 *         rejects an explicit @p MaxDepth smaller than that depth rather than
 *         truncating the path silently.
 * @param cursor The token cursor; consumed up to the first unconsumed token and
 *        left positioned there.
 * @return The matched command, its canonical path, and the stop reason. Performs
 *         no dynamic allocation.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>>
[[nodiscard]] constexpr auto select_command(argument_cursor& cursor)
    -> command_selection<detail::selection_capacity<Tree>, MaxDepth> {
  static_assert(MaxDepth >= detail::tree_path_depth<Tree>(),
                "argpcli select_command: MaxDepth is smaller than the tree's deepest command "
                "path; the canonical path would silently truncate. Increase MaxDepth (its "
                "default already sizes itself from the tree).");
  command_selection<detail::selection_capacity<Tree>, MaxDepth> result{};

  if (Tree.size() == 0) {
    return result;
  }

  std::size_t current = 0;
  std::size_t depth = 0;
  auto stop = selection_stop::exhausted;
  while (!cursor.exhausted()) {
    auto const child = detail::matching_child<Tree>(current, cursor.peek());
    if (child == npos) {
      stop = selection_stop::non_command_token;
      break;
    }
    (void)cursor.advance();
    current = child;
    ++depth;
  }

  result.index_ = current;
  result.depth_ = depth;
  result.stop_ = stop;
  result.path_ = detail::canonical_path<Tree, MaxDepth>(current);
  return result;
}

} // namespace etc::argpcli
