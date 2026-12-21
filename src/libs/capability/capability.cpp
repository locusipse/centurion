/// @file
/// @brief The base of Centurion's capabilities.
module centurion.capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::capability {

namespace {

namespace cap = engine::capability;

/// A capability that is not built on a definition, declared from outside: it forwards every call to the implementation.
class adapted final : public declared_capability {
  std::shared_ptr<engine::capability::capability> _inner;
  admission                                       _policy;

public:
  adapted(std::shared_ptr<engine::capability::capability> inner, admission policy) : _inner(std::move(inner)), _policy(policy) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _inner->descriptor();
  }

  [[nodiscard]] auto implementation_of(engine::json::value input) const -> std::string override {
    return _inner->implementation_of(input);
  }

  [[nodiscard]] auto admission_policy() const -> admission const& override {
    return _policy;
  }

  [[nodiscard]] auto check_grant(std::string_view /*limits_json*/) const -> std::expected<void, std::string> override {
    return {};
  }

  auto call(cap::capability_context context, engine::json::value input, engine::json::value limits)
      -> engine::async::task<cap::call_outcome> override {
    co_return co_await _inner->call(std::move(context), input, limits);
  }
};

/// The grants one group checks at a root run's start.
struct group {
  std::map<std::string, std::shared_ptr<declared_capability>, std::less<>> by_name_;
  std::vector<reserved_name>                                               reserved_;

  /// Checks each grant, in the order given, by the capability it names.
  auto check(std::span<const engine::store::capability_grant> grants) const -> std::expected<void, std::string> {
    for (auto const& grant : grants) {
      if (auto const reserved = std::ranges::find(reserved_, std::string_view{grant.capability_}, &reserved_name::name_);
          reserved != reserved_.end()) {
        return std::unexpected(std::string{reserved->reason_});
      }
      if (auto const found = by_name_.find(grant.capability_); found != by_name_.end()) {
        if (auto const checked = found->second->check_grant(grant.limits_json_); !checked) {
          return checked;
        }
      }
    }
    return {};
  }
};

} // namespace

auto failure(std::string code, std::string message, bool retryable) -> engine::capability::capability_failure {
  return cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = retryable};
}

auto refuse(std::string code, std::string message, bool retryable) -> engine::capability::call_outcome {
  return std::unexpected(failure(std::move(code), std::move(message), retryable));
}

lazy_pool::lazy_pool(pool_size size) noexcept : _size(size) {
}

auto lazy_pool::get() -> engine::async::blocking_executor& {
  std::call_once(_started, [this] {
    _pool = std::make_unique<engine::async::blocking_executor>(
        engine::async::blocking_executor_config{.worker_count_ = _size.workers_, .queue_capacity_ = _size.capacity_});
  });
  return *_pool;
}

forwarding::forwarding(std::shared_ptr<declared_capability> inner) : _inner(std::move(inner)) {
}

auto forwarding::descriptor() const -> cap::capability_descriptor const& {
  return _inner->descriptor();
}

auto forwarding::implementation_of(engine::json::value input) const -> std::string {
  return _inner->implementation_of(input);
}

auto forwarding::admission_policy() const -> admission const& {
  return _inner->admission_policy();
}

auto forwarding::check_grant(std::string_view limits_json) const -> std::expected<void, std::string> {
  return _inner->check_grant(limits_json);
}

auto declare(std::shared_ptr<engine::capability::capability> implementation, admission policy)
    -> std::shared_ptr<declared_capability> {
  return std::make_shared<adapted>(std::move(implementation), policy);
}

auto as_declared(std::shared_ptr<engine::capability::capability> const& implementation) -> std::shared_ptr<declared_capability> {
  return std::dynamic_pointer_cast<declared_capability>(implementation);
}

auto require_declared(std::shared_ptr<engine::capability::capability> const& implementation)
    -> std::expected<std::shared_ptr<declared_capability>, std::string> {
  if (!implementation) {
    return std::unexpected("a capability is missing");
  }
  if (auto declared = as_declared(implementation)) {
    return declared;
  }
  return std::unexpected(std::format("the capability {} declares no admission", implementation->descriptor().name_));
}

auto install(engine::runtime::runtime_options& options, std::vector<std::shared_ptr<declared_capability>> capabilities,
             install_settings settings) -> void {
  auto members       = std::make_shared<group>();
  members->reserved_ = std::move(settings.reserved_);
  for (auto& each : capabilities) {
    members->by_name_.insert_or_assign(each->descriptor().name_, each);
    options.capabilities_.push_back(std::move(each));
  }
  auto const check      = [members](std::span<const engine::store::capability_grant> grants) { return members->check(grants); };
  options.grant_policy_ = [previous = std::move(options.grant_policy_), check, order = settings.order_](
                              std::string_view                                 principal,
                              std::span<const engine::store::capability_grant> grants) -> std::expected<void, std::string> {
    if (order == check_order::before) {
      if (auto const own = check(grants); !own) {
        return own;
      }
    }
    if (previous) {
      if (auto const earlier = previous(principal, grants); !earlier) {
        return earlier;
      }
    }
    return order == check_order::after ? check(grants) : std::expected<void, std::string>{};
  };
}

} // namespace centurion::capability
