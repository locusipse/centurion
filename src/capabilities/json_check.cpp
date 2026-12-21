/// @file
/// @brief The structural JSON Schema check.
module centurion.capabilities.json_check;

import std;
import centurion.engine.json;

namespace centurion::capabilities::json_check {
namespace {

namespace json = engine::json;

constexpr auto max_depth = 64;

auto type_matches(std::string_view name, json::value v) -> bool {
  auto const t = v.type();
  if (name == "object") {
    return t == json::value_type::object;
  }
  if (name == "array") {
    return t == json::value_type::array;
  }
  if (name == "string") {
    return t == json::value_type::string;
  }
  if (name == "boolean") {
    return t == json::value_type::boolean;
  }
  if (name == "null") {
    return t == json::value_type::null;
  }
  if (name == "integer") {
    if (t == json::value_type::signed_integer || t == json::value_type::unsigned_integer) {
      return true;
    }
    auto const d = v.get<double>();
    return t == json::value_type::floating && d && std::isfinite(*d) && std::trunc(*d) == *d;
  }
  if (name == "number") {
    return t == json::value_type::signed_integer || t == json::value_type::unsigned_integer || t == json::value_type::floating;
  }
  return true;
}

auto same(json::value a, json::value b) -> bool {
  if (a.type() != b.type()) {
    auto const x = a.get<double>();
    auto const y = b.get<double>();
    return x && y && *x == *y;
  }
  return json::minify(a).value_or("a") == json::minify(b).value_or("b");
}

auto code_points(std::string_view text) -> std::size_t {
  return static_cast<std::size_t>(
      std::ranges::count_if(text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U; }));
}

auto escape(std::string_view key) -> std::string {
  auto out = std::string{};
  for (auto const c : key) {
    out += c == '~' ? std::string{"~0"} : c == '/' ? std::string{"~1"} : std::string{c};
  }
  return out;
}

auto check(json::value schema, json::value v, std::string const& at, int depth) -> std::optional<std::string>;

// The members of @p list that satisfy @p test (json::array is iterable but not a standard range).
template <typename Test> auto count(json::array const& list, Test test) -> std::size_t {
  auto n = std::size_t{};
  for (auto const each : list) {
    n += test(each) ? 1U : 0U;
  }
  return n;
}

auto fail(std::string const& at, std::string_view keyword) -> std::optional<std::string> {
  return std::format("{} breaks {}", at.empty() ? "/" : at, keyword);
}

auto number_bound(json::value schema, std::string_view key) -> std::optional<double> {
  auto const found = schema.at_key(key).and_then([](json::value b) { return b.get<double>(); });
  return found ? std::optional<double>{*found} : std::nullopt;
}

auto count_bound(json::value schema, std::string_view key) -> std::optional<std::uint64_t> {
  auto const found = schema.at_key(key).and_then([](json::value b) { return b.get<std::uint64_t>(); });
  return found ? std::optional<std::uint64_t>{*found} : std::nullopt;
}

auto check(json::value schema, json::value v, std::string const& at, int depth) -> std::optional<std::string> {
  if (depth > max_depth) {
    return fail(at, "depth");
  }
  if (schema.type() == json::value_type::boolean) {
    return schema.get<bool>().value_or(true) ? std::nullopt : fail(at, "false");
  }
  if (schema.type() != json::value_type::object) {
    return std::nullopt;
  }

  if (auto const type = schema.at_key("type")) {
    auto ok = false;
    if (auto const one = type->get<std::string_view>()) {
      ok = type_matches(*one, v);
    } else if (auto const many = type->get_array()) {
      for (auto const each : *many) {
        ok = ok || type_matches(each.get<std::string_view>().value_or(""), v);
      }
    } else {
      ok = true;
    }
    if (!ok) {
      return fail(at, "type");
    }
  }
  if (auto const options = schema.at_key("enum").and_then([](json::value e) { return e.get_array(); })) {
    if (count(*options, [&](json::value each) { return same(each, v); }) == 0) {
      return fail(at, "enum");
    }
  }
  if (auto const fixed = schema.at_key("const"); fixed && !same(*fixed, v)) {
    return fail(at, "const");
  }

  if (auto const list = schema.at_key("allOf").and_then([](json::value e) { return e.get_array(); })) {
    for (auto const each : *list) {
      if (auto broken = check(each, v, at, depth + 1)) {
        return broken;
      }
    }
  }
  if (auto const list = schema.at_key("anyOf").and_then([](json::value e) { return e.get_array(); })) {
    if (count(*list, [&](json::value each) { return !check(each, v, at, depth + 1); }) == 0) {
      return fail(at, "anyOf");
    }
  }
  if (auto const list = schema.at_key("oneOf").and_then([](json::value e) { return e.get_array(); })) {
    if (count(*list, [&](json::value each) { return !check(each, v, at, depth + 1); }) != 1) {
      return fail(at, "oneOf");
    }
  }

  if (auto const text = v.get<std::string_view>()) {
    auto const n = code_points(*text);
    if (auto const least = count_bound(schema, "minLength"); least && n < *least) {
      return fail(at, "minLength");
    }
    if (auto const most = count_bound(schema, "maxLength"); most && n > *most) {
      return fail(at, "maxLength");
    }
  }
  if (v.type() == json::value_type::signed_integer || v.type() == json::value_type::unsigned_integer ||
      v.type() == json::value_type::floating) {
    auto const d = v.get<double>().value_or(0.0);
    if (auto const b = number_bound(schema, "minimum"); b && d < *b) {
      return fail(at, "minimum");
    }
    if (auto const b = number_bound(schema, "maximum"); b && d > *b) {
      return fail(at, "maximum");
    }
    if (auto const b = number_bound(schema, "exclusiveMinimum"); b && d <= *b) {
      return fail(at, "exclusiveMinimum");
    }
    if (auto const b = number_bound(schema, "exclusiveMaximum"); b && d >= *b) {
      return fail(at, "exclusiveMaximum");
    }
  }

  if (auto const items = v.get_array()) {
    if (auto const least = count_bound(schema, "minItems"); least && items->size() < *least) {
      return fail(at, "minItems");
    }
    if (auto const most = count_bound(schema, "maxItems"); most && items->size() > *most) {
      return fail(at, "maxItems");
    }
    if (auto const each_schema = schema.at_key("items")) {
      auto index = std::size_t{};
      for (auto const each : *items) {
        if (auto broken = check(*each_schema, each, std::format("{}/{}", at, index++), depth + 1)) {
          return broken;
        }
      }
    }
  }

  if (auto const members = v.get_object()) {
    if (auto const least = count_bound(schema, "minProperties"); least && members->size() < *least) {
      return fail(at, "minProperties");
    }
    if (auto const most = count_bound(schema, "maxProperties"); most && members->size() > *most) {
      return fail(at, "maxProperties");
    }
    if (auto const required = schema.at_key("required").and_then([](json::value r) { return r.get_array(); })) {
      for (auto const name : *required) {
        auto const key = name.get<std::string_view>().value_or("");
        if (!v.at_key(key)) {
          return fail(std::format("{}/{}", at, escape(key)), "required");
        }
      }
    }
    auto const extra = schema.at_key("additionalProperties");
    for (auto const entry : *members) {
      auto const here = std::format("{}/{}", at, escape(entry.key_));
      if (auto const own = schema.at_key("properties").and_then([&](json::value p) { return p.at_key(entry.key_); })) {
        if (auto broken = check(*own, entry.value_, here, depth + 1)) {
          return broken;
        }
      } else if (extra) {
        if (extra->type() == json::value_type::boolean && !extra->get<bool>().value_or(true)) {
          return fail(here, "additionalProperties");
        }
        if (auto broken = check(*extra, entry.value_, here, depth + 1)) {
          return broken;
        }
      }
    }
  }
  return std::nullopt;
}

} // namespace

auto violation(engine::json::value schema, engine::json::value instance) -> std::optional<std::string> {
  return check(schema, instance, "", 0);
}

auto violation(std::string_view schema_json, std::string_view instance_json) -> std::optional<std::string> {
  auto const schema   = json::document::parse(schema_json);
  auto const instance = json::document::parse(instance_json);
  if (!schema || !instance) {
    return std::string{"/ is not JSON"};
  }
  return violation(schema->root(), instance->root());
}

} // namespace centurion::capabilities::json_check
