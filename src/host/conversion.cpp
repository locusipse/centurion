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
  std::string              id_;
  std::vector<std::string> kinds_;
  std::vector<std::string> bundles_;
  bool                     repeats_{};
};

auto digits(std::string_view text) -> bool {
  return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

// `change-3` is the step `change`, which repeats; `phase-2.agent` is `phase-*.agent`, whose number is the phase's.
auto numbered(std::string_view key) -> std::pair<std::string, bool> {
  auto id     = std::string{key};
  auto repeat = false;
  if (auto const dash = id.rfind('-'); dash != std::string::npos && dash != 0 && digits(std::string_view{id}.substr(dash + 1))) {
    id.resize(dash);
    repeat = true;
  }
  constexpr auto phase = std::string_view{"phase-"};
  if (auto const dot = id.find('.'); id.starts_with(phase) && dot != std::string::npos &&
                                     digits(std::string_view{id}.substr(phase.size(), dot - phase.size()))) {
    id.replace(phase.size(), dot - phase.size(), "*");
  }
  return {std::move(id), repeat};
}

void add_value(std::vector<std::string>& to, std::string const& value) {
  if (!value.empty() && !std::ranges::contains(to, value)) {
    to.push_back(value);
  }
}

void add(std::vector<listed>& to, std::string id, std::string const& kind, std::string const& bundle, bool repeated) {
  auto at = std::ranges::find(to, id, &listed::id_);
  if (at == to.end()) {
    to.push_back({.id_ = std::move(id), .kinds_ = {}, .bundles_ = {}, .repeats_ = false});
    at = std::prev(to.end());
  }
  add_value(at->kinds_, kind);
  add_value(at->bundles_, bundle);
  at->repeats_ = at->repeats_ || repeated;
}

auto both(std::span<std::string const> values) -> std::string {
  auto out = std::string{};
  for (auto const& each : values) {
    out += std::format("{}{}", out.empty() ? "" : " and ", each);
  }
  return out;
}

// The entries a manifest already lists under @p field.
auto written(json::value const& root, std::string_view field) -> std::vector<json::value> {
  auto out = std::vector<json::value>{};
  if (auto const list = root.at_key(field).and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *list) {
      out.push_back(each);
    }
  }
  return out;
}

auto text_of(json::value const& element, std::string_view key) -> std::string {
  return std::string{element.at_key(key).and_then([](json::value v) { return v.get<std::string_view>(); }).value_or("")};
}

// Whether an entry already written stands for the taken key.
auto covered(std::span<json::value const> entries, std::string_view name_key, std::string_view taken) -> bool {
  return std::ranges::any_of(entries, [&](json::value const& each) {
    return covers(text_of(each, name_key), each.at_key("repeats").has_value(), taken);
  });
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
  if (root.at_key("needs") && root.at_key("grants")) {
    return std::unexpected("bundle.json has both needs and grants; keep one");
  }

  auto const old_steps    = written(root, "steps");
  auto const old_gates    = written(root, "gates");
  auto const old_children = written(root, "children");
  auto       steps        = std::vector<listed>{};
  auto       gates        = std::vector<listed>{};
  auto       children     = std::vector<std::string>{};
  auto const gate         = std::string{gate_kind};
  for (auto const& each : done.cases_) {
    auto seen = std::set<std::string>{};
    auto keys = std::set<std::string>{}; // a child group gives one step for each bundle it starts under one key
    for (auto const& taken : each.steps_) {
      if (covered(old_steps, "id", taken.key_)) {
        continue;
      }
      auto [id, repeated] = numbered(taken.key_);
      if (keys.insert(taken.key_).second) {
        repeated = !seen.insert(id).second || repeated;
      }
      add(steps, std::move(id), taken.kind_, taken.bundle_, repeated);
    }
    seen.clear();
    for (auto const& stopped : each.gates_) {
      if (covered(old_gates, "name", stopped.name_)) {
        continue;
      }
      auto [name, repeated] = numbered(stopped.name_);
      repeated              = !seen.insert(name).second || repeated;
      add(gates, std::move(name), stopped.kind_, {}, repeated);
    }
    for (auto const& child : each.children_) {
      if (!std::ranges::any_of(old_children, [&](json::value v) { return v.get<std::string_view>().value_or("") == child; })) {
        add_value(children, child);
      }
    }
  }
  std::ranges::sort(children);

  auto       out         = conversion{};
  auto       writer      = json::writer{};
  auto const write_steps = [&] {
    writer.key("steps").begin_array();
    for (auto const& each : old_steps) {
      writer.value(each);
    }
    for (auto const& each : steps) {
      // A gate and another step of one name: the step is listed here, the gate among the gates.
      auto kinds = each.kinds_;
      if (kinds.size() > 1) {
        std::erase(kinds, gate);
        out.notes_.push_back(std::format("step {}: taken as {}, and listed once, as {}; give each its own name", each.id_,
                                         both(each.kinds_), kinds.front()));
      }
      writer.begin_object().key("id").value(each.id_).key("kind").value(kinds.front());
      if (kinds.front() == gate) {
        writer.key("gate").value(each.id_);
      }
      if (each.bundles_.size() == 1) {
        writer.key("bundle").value(each.bundles_.front());
      } else if (each.bundles_.size() > 1) {
        out.notes_.push_back(std::format("step {}: starts {}, so it names no bundle", each.id_, both(each.bundles_)));
      }
      if (each.repeats_) {
        writer.key("repeats").value(repeats);
      }
      writer.end_object();
    }
    writer.end_array();
  };
  auto const write_gates = [&] {
    writer.key("gates").begin_array();
    for (auto const& each : old_gates) {
      writer.value(each);
      auto const shows = each.at_key("shows").and_then([](json::value v) { return v.get_array(); });
      out.unshown_     = out.unshown_ || !shows || shows->size() == 0;
    }
    for (auto const& each : gates) {
      out.unshown_ = true;
      writer.begin_object().key("name").value(each.id_).key("kind").value(each.kinds_.front());
      writer.key("shows").begin_array().end_array();
      if (each.repeats_) {
        writer.key("repeats").value(repeats);
      }
      writer.end_object();
    }
    writer.end_array();
  };
  auto const write_children = [&] {
    writer.key("children").begin_array();
    for (auto const& each : old_children) {
      writer.value(each);
    }
    for (auto const& each : children) {
      writer.value(each);
    }
    writer.end_array();
  };

  writer.begin_object();
  for (auto const [key, value] : *root.get_object()) {
    if (key == "schema_version") {
      writer.key(key).value(std::int64_t{2});
    } else if (key == "version") {
      writer.key(key).value(*version + 1);
    } else if (key == "steps") {
      write_steps();
    } else if (key == "gates") {
      write_gates();
    } else if (key == "children") {
      write_children();
    } else {
      writer.key(key == "grants" ? std::string_view{"needs"} : key).value(value);
    }
  }
  auto const absent = [&](std::string_view key) { return !root.at_key(key).has_value(); };
  auto const fixed  = json::document::parse(todo);
  for (auto const key : {"purpose", "requires", "output_contract"}) {
    if (absent(key)) {
      writer.key(key).value(fixed->root());
    }
  }
  if (absent("needs") && absent("grants")) {
    writer.key("needs").begin_array().end_array();
  }
  if (absent("pools")) {
    writer.key("pools").begin_object().end_object();
  }
  if (absent("options")) {
    writer.key("options").begin_object().end_object();
  }
  if (absent("steps")) {
    write_steps();
  }
  if (absent("gates")) {
    write_gates();
  }
  if (absent("children")) {
    write_children();
  }
  if (absent("effects")) {
    writer.key("effects").value(fixed->root());
  }
  if (absent("slots")) {
    writer.key("slots").begin_array().end_array();
  }
  writer.end_object();
  auto const compact = writer.finish();
  if (!compact) {
    return std::unexpected("the new manifest cannot be written");
  }
  auto const whole = json::document::parse(*compact);
  pretty(out.manifest_, whole->root(), 0);
  out.manifest_ += '\n';
  out.version_ = *version + 1;
  return out;
}

} // namespace centurion::host::rehearsal
