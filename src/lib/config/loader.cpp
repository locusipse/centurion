module;

#include <simdjson.h>

module centurion.config;

import std;

namespace centurion::config {
namespace {

/**
 * @brief Recursively flatten a JSON object into dotted-key override pairs.
 * @param object Object to walk.
 * @param prefix Dotted path of the enclosing objects; empty at the root.
 * @param overrides Output list receiving one pair per scalar field.
 * @param context Diagnostic label, typically the file path.
 * @return An error for the first unsupported or out-of-range value, or `std::nullopt` on success.
 */
auto walk_json_object(const simdjson::dom::object& object, const std::string& prefix,
                      std::vector<std::pair<std::string, runtime_value>>& overrides, std::string_view context)
    -> std::optional<error> {
  for (const auto& [key, element] : object) {
    std::string full_key = prefix.empty() ? std::string(key) : std::format("{}.{}", prefix, key);
    switch (element.type()) {
    case simdjson::dom::element_type::OBJECT: {
      simdjson::dom::object nested;
      if (element.get(nested)) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      if (auto nested_error = walk_json_object(nested, full_key, overrides, context)) {
        return nested_error;
      }
      break;
    }
    case simdjson::dom::element_type::BOOL: {
      bool flag{};
      if (element.get(flag)) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      overrides.emplace_back(std::move(full_key), runtime_value{flag});
      break;
    }
    case simdjson::dom::element_type::INT64: {
      std::int64_t number{};
      if (element.get(number)) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      overrides.emplace_back(std::move(full_key), runtime_value{number});
      break;
    }
    case simdjson::dom::element_type::UINT64:
    case simdjson::dom::element_type::BIGINT:
      return error(error_code::invalid_configuration,
                        std::format("{}: \"{}\" is outside the signed 64-bit integer range", context, full_key));
    case simdjson::dom::element_type::DOUBLE: {
      double number{};
      if (element.get(number)) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      overrides.emplace_back(std::move(full_key), runtime_value{number});
      break;
    }
    case simdjson::dom::element_type::STRING: {
      std::string_view text;
      if (element.get(text)) {
        return error(error_code::invalid_configuration, std::format("{}: \"{}\" is not readable", context, full_key));
      }
      overrides.emplace_back(std::move(full_key), runtime_value{std::string(text)});
      break;
    }
    case simdjson::dom::element_type::ARRAY:
    case simdjson::dom::element_type::NULL_VALUE:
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
  simdjson::dom::parser  parser;
  simdjson::dom::element document;
  if (const auto parse_error = parser.parse(simdjson::padded_string(json_text)).get(document); parse_error) {
    return std::unexpected(
        error(error_code::invalid_configuration, std::format("{}: {}", context, simdjson::error_message(parse_error))));
  }

  simdjson::dom::object root;
  if (document.get(root)) {
    return std::unexpected(error(error_code::invalid_configuration, std::format("{}: root must be a JSON object", context)));
  }

  std::vector<std::pair<std::string, runtime_value>> overrides;
  if (auto walk_error = walk_json_object(root, std::string{}, overrides, context)) {
    return std::unexpected(std::move(*walk_error));
  }
  return overrides;
}

} // namespace centurion::config
