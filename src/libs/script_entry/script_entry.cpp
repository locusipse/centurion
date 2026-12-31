/// @file
/// @brief The form of a script's entry.
module centurion.script_entry;

import std;

namespace centurion::script_entry {
namespace {

constexpr auto separator = std::string_view{":./"};

auto label_byte(char byte) -> bool {
  return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '.' ||
         byte == '_' || byte == '/' || byte == '-';
}

auto control(char byte) -> bool {
  auto const value = static_cast<unsigned char>(byte);
  return value < 0x20 || value == 0x7F;
}

} // namespace

auto written_as_script(std::string_view entry) -> bool {
  return !entry.starts_with('/') && entry.contains(separator);
}

auto read(std::string_view entry) -> std::optional<parts> {
  if (!written_as_script(entry) || entry.size() > max_entry_bytes) {
    return std::nullopt;
  }
  auto const at    = entry.find(separator);
  auto const label = entry.substr(0, at);
  auto const path  = entry.substr(at + 1);
  if (label.empty() || label.size() > max_label_bytes || !std::ranges::all_of(label, label_byte) ||
      std::ranges::any_of(path, control) || path.ends_with(' ')) {
    return std::nullopt;
  }
  for (auto const part : std::views::split(path.substr(2), '/')) {
    auto const name = std::string_view{part};
    if (name.empty() || name == "." || name == "..") {
      return std::nullopt;
    }
  }
  if (path.size() == 2 || path.ends_with('/')) {
    return std::nullopt;
  }
  return parts{.label_ = label, .path_ = path};
}

} // namespace centurion::script_entry
