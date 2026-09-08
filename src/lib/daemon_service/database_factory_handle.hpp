/**
 * @file
 * @brief Defines a type-erased database-connection factory for private services.
 *
 * Service adapters retain this exceptional header-only handle so tests and engine composition can supply connection
 * factories without coupling conventional translation units to module implementation types.
 * @see console_engine.hpp
 * @see ingress.hpp
 */
#pragma once

#include <memory>
#include <typeinfo>

namespace centurion::service {

/**
 * @brief Checked opaque carrier for a daemon-owned database connection factory.
 *
 * Conventional service headers cannot name the module-owned store factory
 * directly. This carrier retains its dynamic type and only returns a value
 * after an exact runtime type check, so a mismatched injection fails closed.
 */
class database_factory_handle {
  std::shared_ptr<void> _value;
  const std::type_info* _type{};

public:
  /** @brief Construct an empty, unavailable handle. */
  database_factory_handle() = default;

  /**
   * @brief Erase a typed shared factory while retaining its exact runtime type.
   * @tparam factory_type Concrete factory type.
   * @param value Factory shared with the daemon composition root.
   */
  template <typename factory_type>
  database_factory_handle(std::shared_ptr<factory_type> value) : _value(std::move(value)), _type(&typeid(factory_type)) {
  }

  /**
   * @brief Recover the factory only when its runtime type exactly matches.
   * @tparam factory_type Expected concrete factory type.
   * @return The typed factory, or null for an absent or mismatched value.
   */
  template <typename factory_type>
  [[nodiscard]] auto get() const -> std::shared_ptr<factory_type> {
    if (!_value || _type == nullptr || *_type != typeid(factory_type)) {
      return {};
    }
    return std::static_pointer_cast<factory_type>(_value);
  }

  /**
   * @brief Report whether the handle contains a factory value.
   * @return True when the handle contains a factory value.
   */
  [[nodiscard]] explicit operator bool() const noexcept {
    return static_cast<bool>(_value);
  }
};

} // namespace centurion::service
