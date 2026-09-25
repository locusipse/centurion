/**
 * @file
 * @brief Internal helpers for reading closed JSON configuration documents.
 *
 * Shared by the service-plane and provider loaders so both refuse the same
 * shapes with the same wording: an unknown or duplicate key, or a value of
 * the wrong type, is a named `invalid_configuration` error, never a fallback.
 * Not exported: these are how `centurion.config` reads its own documents,
 * not part of its API.
 */
module;

module centurion.config:fields;

import :error;
import etc.json;
import std;

namespace centurion::config::fields {

/** @brief An `invalid_configuration` error carrying `message`. */
auto invalid(std::string message) -> std::unexpected<error> {
  return std::unexpected(error(error_code::invalid_configuration, std::move(message)));
}

auto member_at(const etc::json::object& object, std::string_view key) -> std::optional<etc::json::value> {
  for (const auto& member : object) {
    if (member.key_ == key) {
      return member.value_;
    }
  }
  return std::nullopt;
}

auto validate_keys(const etc::json::object& object, std::span<const std::string_view> allowed, std::string_view context)
    -> std::expected<void, error> {
  std::vector<std::string_view> observed;
  observed.reserve(object.size());
  for (const auto& member : object) {
    if (!std::ranges::contains(allowed, member.key_)) {
      return invalid(std::format("{}: unknown key \"{}\"", context, member.key_));
    }
    if (std::ranges::contains(observed, member.key_)) {
      return invalid(std::format("{}: duplicate key \"{}\"", context, member.key_));
    }
    observed.push_back(member.key_);
  }
  return {};
}

auto read_object(const etc::json::object& parent, std::string_view key, std::string_view context)
    -> std::expected<std::optional<etc::json::object>, error> {
  const auto value = member_at(parent, key);
  if (!value) {
    return std::optional<etc::json::object>{};
  }
  auto object = value->get_object();
  if (!object) {
    return invalid(std::format("{}: \"{}\" must be an object", context, key));
  }
  return std::optional<etc::json::object>{*object};
}

auto read_string(const etc::json::object& object, std::string_view key, std::string_view context)
    -> std::expected<std::optional<std::string>, error> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::optional<std::string>{};
  }
  auto text = value->get<std::string>();
  if (!text) {
    return invalid(std::format("{}: \"{}\" must be a string", context, key));
  }
  return std::optional<std::string>{std::move(*text)};
}

auto read_bool(const etc::json::object& object, std::string_view key, std::string_view context)
    -> std::expected<std::optional<bool>, error> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::optional<bool>{};
  }
  auto flag = value->get<bool>();
  if (!flag) {
    return invalid(std::format("{}: \"{}\" must be a boolean", context, key));
  }
  return std::optional<bool>{*flag};
}

} // namespace centurion::config::fields
