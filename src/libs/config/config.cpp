/// @file
/// @brief Implements the home directory and the `config.toml` reader.
module;

#include <pwd.h>
#include <unistd.h>

module centurion.config;

import std;

namespace centurion::config {

namespace {

constexpr auto blanks = std::string_view{" \t"};

auto trim(std::string_view text) -> std::string_view {
  auto const first = text.find_first_not_of(blanks);
  if (first == std::string_view::npos) {
    return {};
  }
  return text.substr(first, text.find_last_not_of(blanks) - first + 1);
}

auto is_bare_key_character(char c) -> bool {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

// What a line may continue with after a value or a header: nothing, or a comment.
auto only_comment(std::string_view rest) -> bool {
  rest = trim(rest);
  return rest.empty() || rest.front() == '#';
}

void append_utf8(std::string& out, std::uint32_t code) {
  if (code < 0x80U) {
    out.push_back(static_cast<char>(code));
  } else if (code < 0x800U) {
    out.push_back(static_cast<char>(0xC0U | (code >> 6U)));
    out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
  } else if (code < 0x10000U) {
    out.push_back(static_cast<char>(0xE0U | (code >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
  } else {
    out.push_back(static_cast<char>(0xF0U | (code >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((code >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
  }
}

// The result of reading a basic string: its text and what follows the closing quote, or what is wrong.
struct string_read {
  std::string      text_;
  std::string_view rest_;
};

// @p text starts at the opening quote.
auto read_basic_string(std::string_view text) -> std::expected<string_read, std::string> {
  if (text.starts_with("\"\"\"")) {
    return std::unexpected("multi-line strings are not supported");
  }
  auto out   = std::string{};
  auto index = std::size_t{1};
  while (index < text.size()) {
    auto const c = text[index];
    if (c == '"') {
      return string_read{std::move(out), text.substr(index + 1)};
    }
    if (static_cast<unsigned char>(c) < 0x20U && c != '\t') {
      return std::unexpected("a control character in a string must be escaped");
    }
    if (c != '\\') {
      out.push_back(c);
      ++index;
      continue;
    }
    if (index + 1 >= text.size()) {
      break;
    }
    auto const escape = text[index + 1];
    index += 2;
    switch (escape) {
    case 'b':
      out.push_back('\b');
      break;
    case 't':
      out.push_back('\t');
      break;
    case 'n':
      out.push_back('\n');
      break;
    case 'f':
      out.push_back('\f');
      break;
    case 'r':
      out.push_back('\r');
      break;
    case '"':
      out.push_back('"');
      break;
    case '\\':
      out.push_back('\\');
      break;
    case 'u':
    case 'U': {
      auto const digits = std::size_t{escape == 'u' ? 4U : 8U};
      if (index + digits > text.size()) {
        return std::unexpected("a unicode escape is cut short");
      }
      auto code          = std::uint32_t{0};
      auto [end, status] = std::from_chars(text.data() + index, text.data() + index + digits, code, 16);
      if (status != std::errc{} || end != text.data() + index + digits || code > 0x10FFFFU ||
          (code >= 0xD800U && code <= 0xDFFFU)) {
        return std::unexpected("a unicode escape is not a unicode scalar value");
      }
      append_utf8(out, code);
      index += digits;
      break;
    }
    default:
      return std::unexpected(std::format("the escape \\{} is not supported", escape));
    }
  }
  return std::unexpected("a string is not closed on its line");
}

// The value that starts @p text (already trimmed on the left), with the bytes it takes; only a comment may follow.
auto read_value(std::string_view text, std::size_t line) -> std::expected<value, std::string> {
  auto entry  = value{};
  entry.line_ = line;
  auto rest   = std::string_view{};
  if (text.front() == '"') {
    auto read = read_basic_string(text);
    if (!read) {
      return std::unexpected(std::move(read.error()));
    }
    entry.kind_   = value_kind::string;
    entry.string_ = std::move(read->text_);
    rest          = read->rest_;
  } else if (text.front() == '\'') {
    return std::unexpected("literal strings are not supported, use a basic string");
  } else if (text.front() == '[') {
    return std::unexpected("arrays are not supported");
  } else if (text.front() == '{') {
    return std::unexpected("inline tables are not supported");
  } else {
    auto const end   = text.find_first_of(" \t#");
    auto const token = text.substr(0, end);
    rest             = end == std::string_view::npos ? std::string_view{} : text.substr(end);
    if (token == "true" || token == "false") {
      entry.kind_    = value_kind::boolean;
      entry.boolean_ = token == "true";
    } else {
      auto digits = token;
      if (digits.starts_with('+')) {
        digits.remove_prefix(1);
      }
      if (auto const dot = digits.find('.'); dot != std::string_view::npos) {
        auto const whole    = digits.substr(0, dot);
        auto const fraction = digits.substr(dot + 1);
        auto const numeric  = [](std::string_view part) {
          return !part.empty() && std::ranges::all_of(part, [](char c) { return c >= '0' && c <= '9'; });
        };
        if (!numeric(whole.starts_with('-') ? whole.substr(1) : whole) || !numeric(fraction)) {
          return std::unexpected(
              std::format("the value '{}' is not supported: a decimal number has digits on both sides of the point", token));
        }
        auto number              = 0.0;
        auto const [stop, state] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
        if (state != std::errc{} || stop != digits.data() + digits.size()) {
          return std::unexpected(std::format("the number '{}' is out of range", token));
        }
        entry.kind_    = value_kind::decimal;
        entry.decimal_ = number;
        if (!only_comment(rest)) {
          return std::unexpected("only a comment may follow a value on its line");
        }
        entry.size_ = token.size();
        return entry;
      }
      auto number              = std::int64_t{0};
      auto const [stop, state] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
      auto const decimal       = !digits.empty() && std::ranges::all_of(digits.substr(digits.starts_with('-') ? 1 : 0),
                                                                        [](char c) { return c >= '0' && c <= '9'; });
      if (!decimal || digits == "-") {
        return std::unexpected(
            std::format("the value '{}' is not supported: a value is a basic string, an integer or true or false", token));
      }
      if (state != std::errc{} || stop != digits.data() + digits.size()) {
        return std::unexpected(std::format("the integer '{}' is out of range", token));
      }
      entry.kind_    = value_kind::integer;
      entry.integer_ = number;
    }
  }
  if (!only_comment(rest)) {
    return std::unexpected("only a comment may follow a value on its line");
  }
  // `rest` is the end of `text`, or empty when the value ends it.
  entry.size_ = rest.empty() ? text.size() : static_cast<std::size_t>(rest.data() - text.data());
  return entry;
}

} // namespace

auto document::add(std::string_view table, std::string_view key, value entry) -> bool {
  auto [at, fresh] = _tables.try_emplace(std::string{table});
  (void)fresh;
  return at->second.try_emplace(std::string{key}, std::move(entry)).second;
}

auto document::declare(std::string_view table, std::size_t line) -> bool {
  _headers.try_emplace(std::string{table}, line);
  return _tables.try_emplace(std::string{table}).second;
}

auto document::header_line(std::string_view table) const -> std::size_t {
  auto const found = _headers.find(table);
  return found == _headers.end() ? 0 : found->second;
}

auto document::declared(std::string_view table) const -> bool {
  return _tables.contains(table);
}

auto document::keys(std::string_view table) const -> std::vector<std::string> {
  auto       out   = std::vector<std::string>{};
  auto const named = _tables.find(table);
  if (named != _tables.end()) {
    for (auto const& [key, _] : named->second) {
      out.push_back(key);
    }
  }
  return out;
}

auto document::names_under(std::string_view parent) const -> std::vector<std::string> {
  auto const prefix = std::string{parent} + ".";
  auto       names  = std::vector<std::string>{};
  for (auto const& [name, _] : _tables) {
    if (name.starts_with(prefix)) {
      names.push_back(name.substr(prefix.size()));
    }
  }
  return names;
}

auto document::find_under(std::string_view parent, std::string_view name, std::string_view key) const -> value const* {
  return find(std::string{parent} + "." + std::string{name}, key);
}

auto document::find(std::string_view table, std::string_view key) const -> value const* {
  auto const named = _tables.find(table);
  if (named == _tables.end()) {
    return nullptr;
  }
  auto const entry = named->second.find(key);
  return entry == named->second.end() ? nullptr : &entry->second;
}

auto parse(std::string_view text, std::string_view name) -> std::expected<document, std::string> {
  auto result  = document{};
  auto table   = std::string{};
  auto line_no = std::size_t{0};
  while (!text.empty()) {
    auto const newline = text.find('\n');
    auto       line    = text.substr(0, newline);
    text               = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
    ++line_no;
    auto const* const start = line.data();
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    auto const fail = [&](std::string_view what) { return std::unexpected(std::format("{}:{}: {}", name, line_no, what)); };
    line            = trim(line);
    if (line.empty() || line.front() == '#') {
      continue;
    }
    if (line.front() == '[') {
      if (line.starts_with("[[")) {
        return fail("arrays of tables are not supported");
      }
      // `[name]`, or `[name."quoted"]` for a table named by a string such as a model's name, whose dots are not a path.
      auto const open = trim(line.substr(1));
      auto const bare =
          open.substr(0, open.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-"));
      auto after  = open.substr(bare.size());
      auto header = std::string{bare};
      if (after.starts_with(".\"")) {
        auto quoted = read_basic_string(after.substr(1));
        if (!quoted) {
          return fail(quoted.error());
        }
        if (quoted->text_.empty()) {
          return fail("a quoted table name is empty");
        }
        header += "." + quoted->text_;
        after = quoted->rest_;
      } else if (after.starts_with('.')) {
        return fail(std::format("dotted table names are not supported: {}", line));
      }
      after = trim(after);
      if (bare.empty() || !after.starts_with(']')) {
        return fail(open.find(']') == std::string_view::npos ? "a table header is not closed"
                                                             : "a table name is letters, digits, '_' and '-'");
      }
      if (!only_comment(after.substr(1))) {
        return fail("only a comment may follow a table header on its line");
      }
      table = header;
      if (!result.declare(table, line_no)) {
        return fail(std::format("the table [{}] is written twice", table));
      }
      continue;
    }
    auto const equals = line.find('=');
    if (equals == std::string_view::npos) {
      return fail("expected 'key = value' or a '[table]' header");
    }
    auto const key = trim(line.substr(0, equals));
    if (key.empty() || !std::ranges::all_of(key, is_bare_key_character)) {
      return fail(key.find('.') != std::string_view::npos         ? "dotted keys are not supported"
                  : key.starts_with('"') || key.starts_with('\'') ? "quoted keys are not supported"
                                                                  : "a key is letters, digits, '_' and '-'");
    }
    auto const written = trim(line.substr(equals + 1));
    if (written.empty() || written.front() == '#') {
      return fail(std::format("the key '{}' has no value", key));
    }
    auto entry = read_value(written, line_no);
    if (!entry) {
      return fail(std::format("the key '{}': {}", key, entry.error()));
    }
    entry->column_ = static_cast<std::size_t>(written.data() - start);
    if (!result.add(table, key, std::move(*entry))) {
      return fail(std::format("the key '{}' is written twice in the table [{}]", key, table));
    }
  }
  return result;
}

auto read(std::filesystem::path const& path) -> std::expected<document, std::string> {
  auto status = std::error_code{};
  if (!std::filesystem::exists(path, status)) {
    return document{};
  }
  auto in = std::ifstream{path, std::ios::binary};
  if (!in) {
    return std::unexpected(std::format("{}: cannot be read", path.string()));
  }
  auto text = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  return parse(text, path.string());
}

auto home() -> std::filesystem::path {
  auto const* named = std::getenv("CENTURION_HOME");
  if (named != nullptr && *named != '\0') {
    return std::filesystem::absolute(std::filesystem::path{named}).lexically_normal();
  }
  auto const* user = std::getenv("HOME");
  if (user == nullptr || *user == '\0') {
    auto const* entry = ::getpwuid(::getuid());
    user              = entry != nullptr ? entry->pw_dir : nullptr;
  }
  auto const base = user != nullptr && *user != '\0' ? std::filesystem::path{user} : std::filesystem::path{"."};
  return std::filesystem::absolute(base / ".centurion").lexically_normal();
}

} // namespace centurion::config
