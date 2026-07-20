export module etc.argpcli:dispatch;

import :declaration;
import :names;
import :parse_state;
import std;

// ---------------------------------------------------------------------------
// Runtime handler dispatch over a compile-time declaration tree
//
// The declaration tree is a structural NTTP, so its node count is a constant
// expression and the whole dispatch table is one fixed `std::array` sized by
// `Tree.size()` — no map, no allocation. Handlers are bound by pre-order
// command index at compile time (`on<Index>`), which is the same index a
// completed `parse_state` reports, so the handler body can use that index to
// query typed values (`apply_option_action<Tree, Index, Option>`,
// `state.positional_value(...)`) with compile-time checking.
//
// Bindings are deliberately non-owning: a binding stores the address of a
// caller-owned callable plus a stateless trampoline, mirroring the way
// real consumers capture live session state (an IPC client, an exit code) in
// lambdas the dispatcher must not copy or own. The dispatcher therefore
// allocates nothing and must not outlive its bound handlers.
//
// A selected command with no handler is not an error the dispatcher can
// resolve: consumers route it to help rendering (a bare command group prints
// its own usage). `dispatch` reports it as a structured outcome instead of
// inventing policy here.
// ---------------------------------------------------------------------------

namespace etc::argpcli {

/**
 * @brief Resolve a root-first command-name path to its pre-order index.
 *
 * Walks the tree from the root, matching each supplied name against the
 * canonical names of the current command's direct children. An empty name list
 * resolves to the root. Resolution is authoring-time navigation, so aliases do
 * not participate; the canonical spelling is required. An unknown segment is a
 * hard error (`argpcli dispatch: unknown command path`), never a sentinel, so a
 * typo cannot silently bind a handler to the wrong command.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter.
 * @tparam Names String-like path segment types.
 * @param names Root-first canonical child names, excluding the root itself.
 * @return The pre-order index of the named command.
 */
export template <auto Tree, typename... Names>
consteval auto find_command(Names... names) -> std::size_t {
  if (Tree.count_ == 0) {
    throw "argpcli dispatch: empty tree";
  }
  std::size_t current = 0;
  auto const descend = [&current](std::string_view name) -> bool {
    for (std::size_t index = 0; index < Tree.count_; ++index) {
      if (Tree.nodes_[index].parent_ == current && Tree.nodes_[index].name_.view() == name) {
        current = index;
        return true;
      }
    }
    return false;
  };
  if (!(descend(std::string_view{names}) && ...)) {
    throw "argpcli dispatch: unknown command path";
  }
  return current;
}

/**
 * @brief Stable category for a dispatch that could not invoke a handler.
 */
export enum class dispatch_error_category {
  no_command, ///< The parse state selected no command (an empty tree).
  no_handler  ///< The selected command has no bound handler.
};

/**
 * @brief Structured outcome of a dispatch that invoked nothing.
 *
 * Carries the selected command's pre-order index so a consumer can route a
 * handlerless command group to that command's help page.
 */
export struct dispatch_error {
  /** @brief Why no handler ran. */
  dispatch_error_category category_{dispatch_error_category::no_command};
  /** @brief Pre-order index of the selected command, or @ref npos for none. */
  std::size_t command_index_{npos};

  /**
   * @brief Compare two dispatch failures by their contents.
   * @return True when category and command index match.
   */
  constexpr auto operator==(dispatch_error const&) const -> bool = default;
};

/**
 * @brief A fixed-size, allocation-free handler table for one declaration tree.
 *
 * One slot per pre-order command node. Each bound slot stores a non-owning
 * reference to a caller-owned callable taking the completed parse state and
 * returning a process exit code; the dispatcher must not outlive its handlers.
 * Binding is by compile-time command index so a slot cannot be bound out of
 * range; @ref find_command turns a readable name path into that index.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter.
 * @tparam MaxDepth Maximum representable selection path depth; defaults from
 *         @p Tree exactly as @ref parse does, so the handler state type matches
 *         a default `parse<Tree>` call.
 * @tparam MaxOptionOccurrences Fixed capacity of the option occurrence store.
 * @tparam MaxPositionalOccurrences Fixed capacity of the positional store.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>,
                 std::size_t MaxOptionOccurrences = default_max_occurrences,
                 std::size_t MaxPositionalOccurrences = default_max_positional_occurrences>
class dispatcher {
public:
  /** @brief The parse state a bound handler receives. */
  using state_type = parse_state<detail::state_capacity<Tree>, MaxDepth, MaxOptionOccurrences,
                                 MaxPositionalOccurrences>;

private:
  /** @brief One non-owning binding: a context pointer and its trampoline. */
  struct binding {
    /** @brief Address of the caller-owned callable, or null when unbound. */
    void* context_{nullptr};
    /** @brief Stateless trampoline restoring the callable's type. */
    auto (*invoke_)(void*, state_type const&) -> int {nullptr};
  };

  /** @brief Handler slots indexed by pre-order command index. */
  std::array<binding, Tree.size()> _bindings{};

public:
  /**
   * @brief Bind the handler for one command.
   *
   * The handler is captured by reference, never copied: the binding stores its
   * address and a trampoline, so the callable (and anything it captures) stays
   * caller-owned and the dispatcher allocates nothing. Rebinding a slot
   * replaces the previous handler.
   *
   * @tparam Command Pre-order index of the command; out of range fails to
   *         compile. Resolve readable paths with @ref find_command.
   * @tparam Handler Callable type invocable as `int(state_type const&)`.
   * @param handler Caller-owned callable; it must outlive this dispatcher.
   * @return This dispatcher, for chained binding.
   */
  template <std::size_t Command, typename Handler>
    requires std::is_invocable_r_v<int, Handler&, state_type const&>
  constexpr auto on(Handler& handler) -> dispatcher& {
    static_assert(Command < Tree.size(), "argpcli dispatch: command index out of range");
    // The const_cast only strips what the trampoline immediately restores:
    // for a const callable, Handler deduces const-qualified and the invoke
    // path casts the context back to Handler*, so constness is honored.
    _bindings[Command] =
        binding{.context_ = const_cast<void*>(static_cast<void const*>(std::addressof(handler))),
                .invoke_ = [](void* context, state_type const& state) -> int {
                  return (*static_cast<Handler*>(context))(state);
                }};
    return *this;
  }

  /**
   * @brief Whether a command has a bound handler.
   * @param command_index Pre-order index of the command.
   * @return True when the slot exists and holds a handler.
   */
  [[nodiscard]] constexpr auto bound(std::size_t command_index) const -> bool {
    return command_index < _bindings.size() && _bindings[command_index].invoke_ != nullptr;
  }

  /**
   * @brief Invoke the handler of the command a parse state selected.
   *
   * Dispatch is index-based: the state's matched pre-order command index selects
   * the slot directly. The state is handed to the handler as-is — enforcing
   * parse success first is the caller's policy (a REPL may dispatch a state
   * whose positional tail failed, a CLI may render the error instead).
   *
   * @param state The completed parse state for this dispatcher's tree.
   * @return The handler's exit code, or a @ref dispatch_error when the state
   *         selected no command or the selected command has no handler.
   */
  [[nodiscard]] auto dispatch(state_type const& state) const -> std::expected<int, dispatch_error> {
    std::size_t const index = state.command_index();
    if (index >= _bindings.size()) {
      return std::unexpected(
          dispatch_error{.category_ = dispatch_error_category::no_command, .command_index_ = npos});
    }
    auto const& slot = _bindings[index];
    if (slot.invoke_ == nullptr) {
      return std::unexpected(dispatch_error{.category_ = dispatch_error_category::no_handler,
                                            .command_index_ = index});
    }
    return slot.invoke_(slot.context_, state);
  }
};

} // namespace etc::argpcli
