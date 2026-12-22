/// @file
/// @brief The base of Centurion's capabilities.
///
/// A capability is the code that touches the world, called by an activity under a grant. Every Centurion capability
/// stands on this base, which owns what each of them used to write for itself: who may call it (its admission), the
/// check of the grant's limits at each call, the refusals, the worker pool a call blocks on, and the start-time check of the
/// grants a root run asks for. A capability is left with its descriptor, its limits type and its own logic.
///
/// A capability is written as a definition: a class that satisfies `definition`. Its `admission_policy` is a required
/// static member with no default, so a definition that says nothing does not compile; `declared<D>` is the one class that
/// implements the engine's interface over it, and `make<D>` builds it. A capability that is not built on a definition (a
/// substitute, a wrapper) still passes through `declare` or `forwarding`, so every capability a runtime holds is a
/// `declared_capability` that can say who may call it.
export module centurion.capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::capability {

/// Who may call a capability: only a run of an installed bundle, or any run, for a reason that is written down.
///
/// There are two ways to build one and no default, so a capability that is written without choosing has no admission to
/// hold. Both are `consteval`: an empty code, message or reason is not a constant expression, so it does not compile.
export class admission {
  bool             _open;
  std::string_view _code;
  std::string_view _text;

  consteval admission(bool open, std::string_view code, std::string_view text) : _open(open), _code(code), _text(text) {
  }

public:
  /// A call is admitted only when the run's code and the definition that fixed its grants both come from an installed
  /// bundle (origin `file`). Any other origin is refused with @p refusal_code, which is part of the capability's contract.
  /// @param refusal_code The failure code of a refused call, such as `read_admission_refused`.
  /// @param refusal_message The failure's message.
  /// @return The declaration.
  [[nodiscard]] static consteval auto installed_bundles_only(std::string_view refusal_code, std::string_view refusal_message)
      -> admission {
    if (refusal_code.empty() || refusal_message.empty()) {
      throw "an admission that admits installed bundles only needs its refusal code and message";
    }
    return admission{false, refusal_code, refusal_message};
  }

  /// Any run may call; the grant alone limits what the capability does.
  /// @param reason Why no origin is refused. It is written in words and required.
  /// @return The declaration.
  [[nodiscard]] static consteval auto open(std::string_view reason) -> admission {
    if (reason.empty()) {
      throw "an open admission needs its reason";
    }
    return admission{true, {}, reason};
  }

  /// Whether any run may call.
  /// @return `true` for an open admission.
  [[nodiscard]] constexpr auto is_open() const noexcept -> bool {
    return _open;
  }

  /// The failure code of a refused call.
  /// @return The code, or empty for an open admission.
  [[nodiscard]] constexpr auto code() const noexcept -> std::string_view {
    return _code;
  }

  /// The failure message of a refused call.
  /// @return The message, or empty for an open admission.
  [[nodiscard]] constexpr auto message() const noexcept -> std::string_view {
    return _open ? std::string_view{} : _text;
  }

  /// Why an open admission is open.
  /// @return The reason, or empty for installed bundles only.
  [[nodiscard]] constexpr auto reason() const noexcept -> std::string_view {
    return _open ? _text : std::string_view{};
  }

  /// Whether a call from @p context is admitted: always when open, else only when the run's code and the definition that
  /// fixed its grants are both an installed bundle's.
  /// @param context Where the call comes from.
  /// @return `true` when admitted.
  [[nodiscard]] constexpr auto admits(engine::capability::capability_context const& context) const noexcept -> bool {
    return _open || (context.caller_.origin_ == engine::store::workflow_origin::file &&
                     context.granted_by_.origin_ == engine::store::workflow_origin::file);
  }
};

/// The failure of a call, as a value.
/// @param code The failure code.
/// @param message For people.
/// @param retryable Whether calling again may succeed.
/// @return The failure.
export [[nodiscard]] auto failure(std::string code, std::string message, bool retryable = false)
    -> engine::capability::capability_failure;

/// A refused or failed call, as the outcome a capability returns.
/// @param code The failure code.
/// @param message For people.
/// @param retryable Whether calling again may succeed.
/// @return The outcome holding the failure.
export [[nodiscard]] auto refuse(std::string code, std::string message, bool retryable = false)
    -> engine::capability::call_outcome;

/// The size of a capability's worker pool.
export struct pool_size {
  std::size_t workers_;  ///< Fixed worker count.
  std::size_t capacity_; ///< Calls that may wait for a worker.
};

/// A worker pool made on its first use, so a runtime that never makes the call holds no threads. It is shared by every
/// call of its capability, and it is gone, its workers joined, with the capability.
export class lazy_pool {
  pool_size                                         _size;
  std::once_flag                                    _started;
  std::unique_ptr<engine::async::blocking_executor> _pool;

public:
  /// Prepares a pool that is not started.
  /// @param size Its workers and queue.
  explicit lazy_pool(pool_size size) noexcept;

  /// Returns the pool, starting it when this is the first use.
  /// @return The executor.
  [[nodiscard]] auto get() -> engine::async::blocking_executor&;
};

/// A capability that declares who may call it, and checks the grants a run starts with.
export class declared_capability : public engine::capability::capability {
public:
  /// Returns who may call.
  /// @return The declaration, the same for the capability's whole life.
  [[nodiscard]] virtual auto admission_policy() const -> admission const& = 0;

  /// Checks the limits of a grant of this capability, as a root run's start asks for it.
  /// @param limits_json The grant's limits as JSON text.
  /// @return Nothing, or the message that refuses the start.
  [[nodiscard]] virtual auto check_grant(std::string_view limits_json) const -> std::expected<void, std::string> = 0;
};

/// The base of a capability that wraps another and answers for it: its descriptor, its admission and its grant check are
/// the wrapped capability's. A wrapper derives from it and implements `call`.
export class forwarding : public declared_capability {
  std::shared_ptr<declared_capability> _inner;

protected:
  /// Wraps @p inner.
  /// @param inner The wrapped capability, not null.
  explicit forwarding(std::shared_ptr<declared_capability> inner);

  /// Returns the wrapped capability.
  /// @return It.
  [[nodiscard]] auto inner() const noexcept -> std::shared_ptr<declared_capability> const& {
    return _inner;
  }

public:
  /// Returns the wrapped capability's descriptor.
  /// @return The descriptor.
  [[nodiscard]] auto descriptor() const -> engine::capability::capability_descriptor const& override;

  /// Names the implementation as the wrapped capability does, so the effect row of a call through a wrapper is the
  /// wrapped capability's.
  /// @param input The call's input.
  /// @return The implementation's name.
  [[nodiscard]] auto implementation_of(engine::json::value input) const -> std::string override;

  /// Returns the wrapped capability's admission.
  /// @return The declaration.
  [[nodiscard]] auto admission_policy() const -> admission const& override;

  /// Checks a grant as the wrapped capability does.
  /// @param limits_json The grant's limits as JSON text.
  /// @return Nothing, or the message that refuses the start.
  [[nodiscard]] auto check_grant(std::string_view limits_json) const -> std::expected<void, std::string> override;
};

/// Declares the admission of a capability that is not built on a definition, such as a substitute or a test double. The
/// result answers for @p implementation: it has its descriptor and it forwards every call, and what @p policy says is what
/// the capability itself enforces. Its start-time grant check allows every grant.
/// @param implementation The capability.
/// @param policy Who may call it.
/// @return The declared capability.
export [[nodiscard]] auto declare(std::shared_ptr<engine::capability::capability> implementation, admission policy)
    -> std::shared_ptr<declared_capability>;

/// Returns @p implementation as a declared capability.
/// @param implementation Any capability, such as an element of `runtime_options::capabilities_`.
/// @return The declared capability, or null when it is not one.
export [[nodiscard]] auto as_declared(std::shared_ptr<engine::capability::capability> const& implementation)
    -> std::shared_ptr<declared_capability>;

/// Returns @p implementation as a declared capability, or the refusal that names it. A wrapper or a composition that
/// meets a capability which declares no admission refuses it, in place of passing it over.
/// @param implementation Any capability, such as an element of `runtime_options::capabilities_`.
/// @return The declared capability, or the message that says which capability declares nothing.
export [[nodiscard]] auto require_declared(std::shared_ptr<engine::capability::capability> const& implementation)
    -> std::expected<std::shared_ptr<declared_capability>, std::string>;

/// How the limits of a grant are read at each call: from JSON text.
template <class D>
concept reads_text_limits = requires(std::string_view text) {
  { D::parse_limits(text) } -> std::same_as<std::expected<typename D::limits, std::string>>;
};

/// How the limits of a grant are read at each call: from the grant's JSON value.
template <class D>
concept reads_value_limits = requires(engine::json::value value) {
  { D::parse_limits(value) } -> std::same_as<std::expected<typename D::limits, std::string>>;
};

/// Whether a definition declares a worker pool.
template <class D>
concept has_pool = requires {
  { D::pool } -> std::convertible_to<pool_size>;
};

/// A definition with no pool runs a call from its context, input and limits.
template <class D>
concept runs_without_pool = !has_pool<D> && requires(D& d, engine::capability::capability_context context,
                                                     engine::json::value input, typename D::limits const& granted) {
  { d.run(std::move(context), input, granted) } -> std::same_as<engine::async::task<engine::capability::call_outcome>>;
};

/// A definition with a pool also takes the pool, which starts on its first use.
template <class D>
concept runs_with_pool = has_pool<D> && requires(D& d, engine::capability::capability_context context, engine::json::value input,
                                                 typename D::limits const& granted, lazy_pool& pool) {
  { d.run(std::move(context), input, granted, pool) } -> std::same_as<engine::async::task<engine::capability::call_outcome>>;
};

/// What a capability is left with once the base owns the rest.
///
/// A definition has, as static members: `admission_policy`, a `static constexpr admission const`, which is required and
/// has no default; `limits`, the type its grant's limits parse to; and `parse_limits`, which reads a grant's limits from
/// JSON text (or from the grant's JSON value) to `std::expected<limits, std::string>`. It has `descriptor()`, and `run`,
/// which makes one call: `run(context, input, limits)`, or with the pool as the last argument when `pool`, a
/// `static constexpr pool_size`, is declared. It may also declare:
///
/// - `bad_grant_message`, a `std::string_view`: the message of a refused grant at call time. Without it, the message of an
///   installed-bundles-only capability is "the <name> grant is not valid", and an open capability's is the parser's text
///   (code `invalid_grant`).
/// - `bad_grant_code`, a `std::string_view`: the code of a refused grant at call time, in place of the admission code of an
///   installed-bundles-only capability. Without a `bad_grant_message` the message is then the parser's text.
/// - `check_grant(std::string_view)`: the start-time check of a grant, returning `std::expected<void, std::string>`, in
///   place of parsing the limits (which gives "<name> limits refused: <why>").
/// - `verify_grant(limits const&)`: a check of the parsed limits that only a start makes, such as that a directory exists;
///   its refusal reads "<name> limits refused: <why>" too.
/// - `implementation_of(input)`, a const member returning `std::string`: the implementation that answers a call with
///   this input, for the effect log, where one name has several implementations. Without it, the descriptor's label.
/// - `before_admission(context)`: a refusal, as `std::optional<capability_failure>`, that comes before admission.
export template <class D>
concept definition = requires(D const& d) {
  { D::admission_policy } -> std::same_as<admission const&>;
  typename D::limits;
  { d.descriptor() } -> std::same_as<engine::capability::capability_descriptor const&>;
} && (reads_text_limits<D> || reads_value_limits<D>) && (runs_without_pool<D> || runs_with_pool<D>);

/// The pool a definition declares, or none.
/// @tparam D The definition.
/// @return Its size, or zero workers.
template <class D> constexpr auto pool_of() noexcept -> pool_size {
  if constexpr (has_pool<D>) {
    return D::pool;
  } else {
    return pool_size{0, 0};
  }
}

/// The one class that implements the engine's capability over a definition: admission first, then the grant's limits, then
/// the definition's own `run`.
/// @tparam D The definition.
export template <definition D> class declared final : public declared_capability {
  D         _definition;
  lazy_pool _pool{pool_of<D>()};

  /// Reads the call's grant, or the failure that refuses it.
  auto limits_of(engine::json::value limits) const -> std::expected<typename D::limits, engine::capability::capability_failure> {
    constexpr auto installed_only = !D::admission_policy.is_open();
    auto const     refused        = [&](std::string const& why) {
      auto const message = [&]() -> std::string {
        if constexpr (requires { D::bad_grant_message; }) {
          return std::string{D::bad_grant_message};
        } else if constexpr (installed_only && !requires { D::bad_grant_code; }) {
          return std::format("the {} grant is not valid", _definition.descriptor().name_);
        } else {
          return why;
        }
      }();
      auto const code = [&]() -> std::string {
        if constexpr (requires { D::bad_grant_code; }) {
          return std::string{D::bad_grant_code};
        } else if constexpr (installed_only) {
          return std::string{D::admission_policy.code()};
        } else {
          return "invalid_grant";
        }
      }();
      return std::unexpected(failure(code, message));
    };
    if constexpr (reads_text_limits<D>) {
      auto const text = engine::json::minify(limits);
      if (!text) {
        return refused("the grant is not valid");
      }
      auto parsed = D::parse_limits(*text);
      if (!parsed) {
        return refused(parsed.error());
      }
      return std::move(*parsed);
    } else {
      auto parsed = D::parse_limits(limits);
      if (!parsed) {
        return refused(parsed.error());
      }
      return std::move(*parsed);
    }
  }

public:
  /// Builds the definition in place.
  /// @param arguments What the definition's constructor takes.
  template <class... Arguments>
  explicit declared(std::in_place_t, Arguments&&... arguments) : _definition(std::forward<Arguments>(arguments)...) {
  }

  /// Returns the definition, for a caller that must reach what is its own, such as a binding.
  /// @return The definition.
  [[nodiscard]] auto get() noexcept -> D& {
    return _definition;
  }

  /// Returns the definition's descriptor.
  /// @return The descriptor.
  [[nodiscard]] auto descriptor() const -> engine::capability::capability_descriptor const& override {
    return _definition.descriptor();
  }

  /// Names the implementation that answers a call: the definition's, when it has several, else the descriptor's label.
  /// @param input The call's input.
  /// @return The implementation's name.
  [[nodiscard]] auto implementation_of(engine::json::value input) const -> std::string override {
    if constexpr (requires { _definition.implementation_of(input); }) {
      return _definition.implementation_of(input);
    } else {
      return _definition.descriptor().implementation_;
    }
  }

  /// Returns the definition's declared admission.
  /// @return The declaration.
  [[nodiscard]] auto admission_policy() const -> admission const& override {
    return D::admission_policy;
  }

  /// Checks a grant as the definition reads its limits.
  /// @param limits_json The grant's limits as JSON text.
  /// @return Nothing, or the message that refuses the start.
  [[nodiscard]] auto check_grant(std::string_view limits_json) const -> std::expected<void, std::string> override {
    if constexpr (requires { D::check_grant(limits_json); }) {
      return D::check_grant(limits_json);
    } else {
      auto const& name    = _definition.descriptor().name_;
      auto const  refused = [&](std::string const& why) {
        return std::unexpected(std::format("{} limits refused: {}", name, why));
      };
      auto const parsed = [&]() -> std::expected<typename D::limits, std::string> {
        if constexpr (reads_text_limits<D>) {
          return D::parse_limits(limits_json);
        } else {
          auto const document = engine::json::document::parse(limits_json);
          if (!document) {
            return std::unexpected("the limits are not JSON");
          }
          return D::parse_limits(document->root());
        }
      }();
      if (!parsed) {
        return refused(parsed.error());
      }
      if constexpr (requires { D::verify_grant(*parsed); }) {
        if (auto const verified = D::verify_grant(*parsed); !verified) {
          return refused(verified.error());
        }
      }
      return {};
    }
  }

  /// Admits the call, reads the grant's limits and runs the definition.
  /// @param context Where the call comes from.
  /// @param input The call's input.
  /// @param limits The grant's limits.
  /// @return The call's outcome.
  auto call(engine::capability::capability_context context, engine::json::value input, engine::json::value limits)
      -> engine::async::task<engine::capability::call_outcome> override {
    if constexpr (requires { D::before_admission(context); }) {
      if (auto stopped = D::before_admission(context)) {
        co_return std::unexpected(std::move(*stopped));
      }
    }
    if (!D::admission_policy.admits(context)) {
      co_return refuse(std::string{D::admission_policy.code()}, std::string{D::admission_policy.message()});
    }
    auto const granted = limits_of(limits);
    if (!granted) {
      co_return std::unexpected(granted.error());
    }
    if constexpr (has_pool<D>) {
      co_return co_await _definition.run(std::move(context), input, *granted, _pool);
    } else {
      co_return co_await _definition.run(std::move(context), input, *granted);
    }
  }
};

/// Builds a capability over definition @p D.
/// @tparam D The definition.
/// @param arguments What its constructor takes.
/// @return The capability.
export template <definition D, class... Arguments>
[[nodiscard]] auto make(Arguments&&... arguments) -> std::shared_ptr<declared<D>> {
  return std::make_shared<declared<D>>(std::in_place, std::forward<Arguments>(arguments)...);
}

/// A name no capability may be granted at all, with what refuses it.
export struct reserved_name {
  std::string_view name_;   ///< The capability's name.
  std::string_view reason_; ///< The whole refusal message.
};

/// When a group's check of a start's grants runs, relative to the policy the options already hold.
export enum class check_order : std::uint8_t {
  after,  ///< The earlier policy first, then this group's: a refusal of the earlier one is reported first.
  before, ///< This group's first.
};

/// How a group of capabilities is installed.
export struct install_settings {
  check_order                order_{check_order::after}; ///< Where the group's check stands among the groups.
  std::vector<reserved_name> reserved_{};                ///< Names refused whole, with no capability behind them.
};

/// Appends @p capabilities to `options.capabilities_` and registers their start-time grant checks, as a group, in
/// `options.grant_policy_`: for each grant of a start, in the order the start lists them, the check of the capability the
/// grant names. A grant that names no capability of the group is not this group's to refuse. The groups keep the order they
/// are installed in, or the order @p settings gives, so the first refusal of a start with several bad grants does not depend
/// on how many groups a runtime has.
/// @param options The runtime composition to extend.
/// @param capabilities The group.
/// @param settings Where its check stands and which names it reserves.
export auto install(engine::runtime::runtime_options& options, std::vector<std::shared_ptr<declared_capability>> capabilities,
                    install_settings settings = {}) -> void;

} // namespace centurion::capability
