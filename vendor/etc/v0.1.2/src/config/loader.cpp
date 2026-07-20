module etc.config;

import etc.json;
import std;

namespace etc::config {
namespace {

/**
 * @brief Recursively flatten a JSON object into dotted-key override pairs.
 * @param object Object to walk.
 * @param prefix Dotted path of the enclosing objects; empty at the root.
 * @param overrides Output list receiving one pair per scalar field.
 * @param context Diagnostic label, typically the file path.
 * @return An error for the first unsupported or out-of-range value, or `std::nullopt` on success.
 */
auto walk_json_object(const etc::json::object& object, const std::string& prefix,
                      std::vector<std::pair<std::string, runtime_value>>& overrides, std::string_view context)
    -> std::optional<error> {
  for (const auto& [key, element] : object) {
    std::string full_key = prefix.empty() ? std::string(key) : std::format("{}.{}", prefix, key);
    switch (element.type()) {
    case etc::json::value_type::object: {
      auto nested = element.get_object();
      if (!nested) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      if (auto nested_error = walk_json_object(*nested, full_key, overrides, context)) {
        return nested_error;
      }
      break;
    }
    case etc::json::value_type::boolean: {
      auto flag = element.get<bool>();
      if (!flag) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      overrides.emplace_back(std::move(full_key), runtime_value{*flag});
      break;
    }
    case etc::json::value_type::signed_integer: {
      auto number = element.get<std::int64_t>();
      if (!number) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      overrides.emplace_back(std::move(full_key), runtime_value{*number});
      break;
    }
    case etc::json::value_type::unsigned_integer:
    case etc::json::value_type::big_integer:
      return error(error_code::invalid_configuration,
                        std::format("{}: \"{}\" is outside the signed 64-bit integer range", context, full_key));
    case etc::json::value_type::floating: {
      auto number = element.get<double>();
      if (!number) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      overrides.emplace_back(std::move(full_key), runtime_value{*number});
      break;
    }
    case etc::json::value_type::string: {
      auto text = element.get<std::string_view>();
      if (!text) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      overrides.emplace_back(std::move(full_key), runtime_value{std::string(*text)});
      break;
    }
    case etc::json::value_type::array:
    case etc::json::value_type::null:
      return error(error_code::invalid_configuration,
                        std::format("{}: \"{}\" holds an unsupported JSON type (arrays and null are not configuration values)",
                                    context, full_key));
    }
  }
  return std::nullopt;
}

} // namespace

auto parse_json_overrides(std::string_view json_text, std::string_view context)
    -> std::expected<std::vector<std::pair<std::string, runtime_value>>, error> {
  auto document = etc::json::document::parse(json_text);
  if (!document) {
    return std::unexpected(
        error(error_code::invalid_configuration, std::format("{}: {}", context, document.error().message())));
  }

  auto root = document->root().get_object();
  if (!root) {
    return std::unexpected(error(error_code::invalid_configuration, std::format("{}: root must be a JSON object", context)));
  }

  std::vector<std::pair<std::string, runtime_value>> overrides;
  if (auto walk_error = walk_json_object(*root, std::string{}, overrides, context)) {
    return std::unexpected(std::move(*walk_error));
  }
  return overrides;
}

} // namespace etc::config
