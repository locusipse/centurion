/// @file
/// @brief Implements the conversion of a manifest of the earlier form.
module centurion.host.rehearsal;

import std;
import centurion.engine.json;

namespace centurion::host::rehearsal {

namespace {

namespace json = engine::json;

constexpr auto todo    = std::string_view{R"("TODO")"};
constexpr auto repeats = std::string_view{"each time"};

auto json_string(std::string_view text) -> std::string {
  auto out = json::writer{};
  out.value(text);
  return out.finish().value_or(R"("")");
}

// Indented by two spaces; an array of scalars stays on one line.
void pretty(std::string& out, json::value const& element, std::size_t depth) {
  auto const indent = std::string(2 * (depth + 1), ' ');
  auto const close  = std::string(2 * depth, ' ');
  if (auto const members = element.get_object()) {
    if (members->size() == 0) {
      out += "{}";
      return;
    }
    auto separator = std::string_view{"{\n"};
    for (auto const [key, value] : *members) {
      out += std::format("{}{}{}: ", separator, indent, json_string(key));
      pretty(out, value, depth + 1);
      separator = ",\n";
    }
    out += std::format("\n{}}}", close);
    return;
  }
  if (auto const list = element.get_array()) {
    auto nested = false;
    for (auto const each : *list) {
      nested = nested || each.type() == json::value_type::object || each.type() == json::value_type::array;
    }
    if (list->size() == 0) {
      out += "[]";
      return;
    }
    auto separator = std::string{nested ? std::format("[\n{}", indent) : "["};
    for (auto const each : *list) {
      out += separator;
      pretty(out, each, depth + 1);
      separator = nested ? std::format(",\n{}", indent) : ", ";
    }
    out += nested ? std::format("\n{}]", close) : "]";
    return;
  }
  out += json::minify(element).value_or("null");
}

struct listed {
  std::string id_;
  std::string kind_;
  std::string bundle_;
  bool        repeats_{};
};

// `change-3` is the step `change`, which repeats.
auto numbered(std::string_view key) -> std::pair<std::string, bool> {
  auto const dash = key.rfind('-');
  if (dash == std::string_view::npos || dash == 0 || dash + 1 == key.size() ||
      !std::ranges::all_of(key.substr(dash + 1), [](char c) { return c >= '0' && c <= '9'; })) {
    return {std::string{key}, false};
  }
  return {std::string{key.substr(0, dash)}, true};
}

void add(std::vector<listed>& to, listed entry) {
  auto const at = std::ranges::find(to, entry.id_, &listed::id_);
  if (at == to.end()) {
    to.push_back(std::move(entry));
  } else {
    at->repeats_ = at->repeats_ || entry.repeats_;
  }
}

} // namespace

auto convert(std::string_view manifest, record const& done) -> std::expected<conversion, std::string> {
  auto const document = json::document::parse(manifest);
  if (!document || !document->root().get_object()) {
    return std::unexpected("bundle.json is not a JSON object");
  }
  auto const root = document->root();
  auto const form = root.at_key("schema_version").and_then([](json::value v) { return v.get<std::int64_t>(); }).value_or(0);
  if (form != 1) {
    return std::unexpected(std::format("bundle.json has schema_version {}; only the earlier form, 1, is converted", form));
  }
  auto const version = root.at_key("version").and_then([](json::value v) { return v.get<std::uint64_t>(); });
  if (!version) {
    return std::unexpected("bundle.json names no version");
  }

  auto steps    = std::vector<listed>{};
  auto gates    = std::vector<listed>{};
  auto children = std::vector<std::string>{};
  for (auto const& each : done.cases_) {
    auto seen = std::set<std::string>{};
    for (auto const& taken : each.steps_) {
      auto [id, repeated] = numbered(taken.key_);
      repeated            = !seen.insert(id).second || repeated;
      add(steps, {.id_ = std::move(id), .kind_ = taken.kind_, .bundle_ = taken.bundle_, .repeats_ = repeated});
    }
    seen.clear();
    for (auto const& stopped : each.gates_) {
      auto [name, repeated] = numbered(stopped.name_);
      repeated              = !seen.insert(name).second || repeated;
      add(gates, {.id_ = std::move(name), .kind_ = stopped.kind_, .bundle_ = {}, .repeats_ = repeated});
    }
    for (auto const& child : each.children_) {
      if (!std::ranges::contains(children, child)) {
        children.push_back(child);
      }
    }
  }
  std::ranges::sort(children);

  auto out = json::writer{};
  out.begin_object();
  for (auto const [key, value] : *root.get_object()) {
    if (key == "schema_version") {
      out.key(key).value(std::int64_t{2});
    } else if (key == "version") {
      out.key(key).value(*version + 1);
    } else {
      out.key(key == "grants" ? std::string_view{"needs"} : key).value(value);
    }
  }
  auto const absent = [&](std::string_view key) { return !root.at_key(key).has_value(); };
  auto const fixed  = json::document::parse(todo);
  out.key("purpose").value(fixed->root()).key("requires").value(fixed->root()).key("output_contract").value(fixed->root());
  if (absent("grants")) {
    out.key("needs").begin_array().end_array();
  }
  if (absent("pools")) {
    out.key("pools").begin_object().end_object();
  }
  out.key("options").begin_object().end_object();
  out.key("steps").begin_array();
  for (auto const& each : steps) {
    out.begin_object().key("id").value(each.id_).key("kind").value(each.kind_);
    if (each.kind_ == gate_kind) {
      out.key("gate").value(each.id_);
    }
    if (!each.bundle_.empty()) {
      out.key("bundle").value(each.bundle_);
    }
    if (each.repeats_) {
      out.key("repeats").value(repeats);
    }
    out.end_object();
  }
  out.end_array().key("gates").begin_array();
  for (auto const& each : gates) {
    out.begin_object().key("name").value(each.id_).key("kind").value(each.kind_).key("shows").begin_array().end_array();
    if (each.repeats_) {
      out.key("repeats").value(repeats);
    }
    out.end_object();
  }
  out.end_array().key("children").begin_array();
  for (auto const& child : children) {
    out.value(child);
  }
  out.end_array().key("effects").value(fixed->root()).key("slots").begin_array().end_array().end_object();
  auto const compact = out.finish();
  if (!compact) {
    return std::unexpected("the new manifest cannot be written");
  }
  auto const whole = json::document::parse(*compact);
  auto       text  = std::string{};
  pretty(text, whole->root(), 0);
  text += '\n';
  return conversion{.manifest_ = std::move(text), .version_ = *version + 1};
}

} // namespace centurion::host::rehearsal
