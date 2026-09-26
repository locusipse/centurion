/**
 * @file
 * @brief Internal JSON access shared by the vendor stream parsers.
 *
 * Not exported. A vendor's stream is the vendor's: a field it renames or
 * retypes must degrade a verdict, never crash the parser, so every lookup
 * here treats a missing or wrongly typed field as absent.
 */
module;

module centurion.provider:stream;

import etc.json;
import std;

namespace centurion::provider::detail {

/// One parsed JSON object, with typed lookups that treat a missing or
/// wrongly typed field as absent: a stream is the vendor's, and a field it
/// changes must degrade the verdict, not crash the parser.
///
/// `etc::json` objects and values are handles into their document's buffer,
/// so the view shares ownership of that document; a child view shares the
/// same one. Holding an object past its document is a use-after-free.
class object_view {
  std::shared_ptr<const etc::json::document> _document;
  etc::json::object                          _object;

public:
  object_view(std::shared_ptr<const etc::json::document> document, etc::json::object object)
      : _document(std::move(document)), _object(std::move(object)) {
  }

  [[nodiscard]] auto value(std::string_view key) const -> std::optional<etc::json::value> {
    for (const auto& member : _object) {
      if (member.key_ == key) {
        return member.value_;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] auto text(std::string_view key) const -> std::optional<std::string> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    auto text = found->get<std::string>();
    return text ? std::optional{std::move(*text)} : std::nullopt;
  }

  [[nodiscard]] auto integer(std::string_view key) const -> std::optional<std::int64_t> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    auto number = found->get<std::int64_t>();
    return number ? std::optional{*number} : std::nullopt;
  }

  [[nodiscard]] auto number(std::string_view key) const -> std::optional<double> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    if (auto real = found->get<double>()) {
      return *real;
    }
    if (auto whole = found->get<std::int64_t>()) {
      return static_cast<double>(*whole);
    }
    return std::nullopt;
  }

  [[nodiscard]] auto flag(std::string_view key) const -> std::optional<bool> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    auto flag = found->get<bool>();
    return flag ? std::optional{*flag} : std::nullopt;
  }

  [[nodiscard]] auto child(std::string_view key) const -> std::optional<object_view> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    auto object = found->get_object();
    return object ? std::optional{object_view(_document, std::move(*object))} : std::nullopt;
  }
};

auto parse_object(std::string_view line) -> std::optional<object_view> {
  auto parsed = etc::json::document::parse(line);
  if (!parsed) {
    return std::nullopt;
  }
  // Moved into shared ownership BEFORE any handle is taken from it.
  auto document = std::make_shared<const etc::json::document>(std::move(*parsed));
  auto object   = document->root().get_object();
  if (!object) {
    return std::nullopt;
  }
  return object_view(std::move(document), std::move(*object));
}

auto unsigned_of(const object_view& object, std::string_view key) -> std::optional<std::uint64_t> {
  const auto value = object.integer(key);
  return value && *value >= 0 ? std::optional{static_cast<std::uint64_t>(*value)} : std::nullopt;
}

} // namespace centurion::provider::detail
