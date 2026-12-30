/// @file
/// @brief Reads what a bundle's text uses: the manifest, and the Lua files as tokens, never run.
module;

module centurion.host.tool_changes;

import std;
import centurion.engine.json;

namespace centurion::host::tool_changes {

namespace {

namespace json = engine::json;

constexpr auto library_module = std::string_view{"centurion.workflow"};

// ---------------------------------------------------------------------------
// tokens

enum class token_kind { name, string, number, symbol };

struct token {
  token_kind  kind_;
  std::string text_; // a string's value, else the source text
  int         line_;
};

auto is_digit(char c) -> bool {
  return c >= '0' && c <= '9';
}

auto is_word(char c) -> bool {
  return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

// The level of a long bracket `[==[` at @p at, or -1.
auto long_level(std::string_view text, std::size_t at) -> int {
  if (at >= text.size() || text[at] != '[') {
    return -1;
  }
  auto end = at + 1;
  while (end < text.size() && text[end] == '=') {
    ++end;
  }
  return end < text.size() && text[end] == '[' ? static_cast<int>(end - at - 1) : -1;
}

void append_utf8(std::string& out, std::uint32_t code) {
  if (code < 0x80U) {
    out += static_cast<char>(code);
  } else if (code < 0x800U) {
    out += static_cast<char>(0xC0U | (code >> 6U));
    out += static_cast<char>(0x80U | (code & 0x3FU));
  } else {
    out += static_cast<char>(0xE0U | (code >> 12U));
    out += static_cast<char>(0x80U | ((code >> 6U) & 0x3FU));
    out += static_cast<char>(0x80U | (code & 0x3FU));
  }
}

auto hex_value(char c) -> std::uint32_t {
  if (is_digit(c)) {
    return static_cast<std::uint32_t>(c - '0');
  }
  return static_cast<std::uint32_t>((c | 0x20) - 'a' + 10) & 0xFU;
}

// The value of a quoted string that starts at @p at, which is left after its closing quote.
auto quoted(std::string_view text, std::size_t& at, int& line) -> std::string {
  auto const quote = text[at++];
  auto       out   = std::string{};
  while (at < text.size() && text[at] != quote && text[at] != '\n') {
    if (text[at] != '\\' || at + 1 >= text.size()) {
      out += text[at++];
      continue;
    }
    auto const next = text[at + 1];
    at += 2;
    if (is_digit(next)) {
      auto code = static_cast<std::uint32_t>(next - '0');
      for (auto count = 1; count < 3 && at < text.size() && is_digit(text[at]); ++count) {
        code = code * 10U + static_cast<std::uint32_t>(text[at++] - '0');
      }
      out += static_cast<char>(code & 0xFFU);
    } else if (next == 'x' && at + 1 < text.size()) {
      out += static_cast<char>((hex_value(text[at]) << 4U) | hex_value(text[at + 1]));
      at += 2;
    } else if (next == 'u' && at < text.size() && text[at] == '{') {
      auto code = std::uint32_t{0};
      for (++at; at < text.size() && text[at] != '}'; ++at) {
        code = (code << 4U) | hex_value(text[at]);
      }
      ++at;
      append_utf8(out, code);
    } else if (next == 'z') {
      while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')) {
        line += text[at++] == '\n' ? 1 : 0;
      }
    } else {
      line += next == '\n' ? 1 : 0;
      out += next == 'n' ? '\n' : next == 't' ? '\t' : next;
    }
  }
  ++at;
  return out;
}

auto tokens_of(std::string_view text) -> std::vector<token> {
  auto out  = std::vector<token>{};
  auto line = 1;
  auto at   = std::size_t{0};
  // The body of a long bracket that starts at `at`, which is left after its end.
  auto const long_body = [&](int level) {
    auto const closing = "]" + std::string(static_cast<std::size_t>(level), '=') + "]";
    auto       from    = at + static_cast<std::size_t>(level) + 2;
    auto const found   = text.find(closing, from);
    auto const end     = found == std::string_view::npos ? text.size() : found;
    if (from < end && text[from] == '\n') {
      ++from;
      ++line;
    }
    auto body = std::string{text.substr(from, end - from)};
    line += static_cast<int>(std::ranges::count(body, '\n'));
    at = found == std::string_view::npos ? text.size() : found + closing.size();
    return body;
  };
  while (at < text.size()) {
    auto const c = text[at];
    if (c == '\n') {
      ++line;
      ++at;
    } else if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
      ++at;
    } else if (text.substr(at).starts_with("--")) {
      at += 2;
      if (auto const level = long_level(text, at); level >= 0) {
        static_cast<void>(long_body(level));
      } else {
        at = std::min(text.find('\n', at), text.size());
      }
    } else if (c == '"' || c == '\'') {
      auto const begun = line;
      auto       value = quoted(text, at, line);
      out.push_back({.kind_ = token_kind::string, .text_ = std::move(value), .line_ = begun});
    } else if (auto const level = long_level(text, at); level >= 0) {
      auto const begun = line;
      auto       value = long_body(level);
      out.push_back({.kind_ = token_kind::string, .text_ = std::move(value), .line_ = begun});
    } else if (is_word(c)) {
      auto end = at;
      while (end < text.size() && (is_word(text[end]) || (is_digit(c) && text[end] == '.'))) {
        ++end;
      }
      out.push_back({.kind_ = is_digit(c) ? token_kind::number : token_kind::name,
                     .text_ = std::string{text.substr(at, end - at)},
                     .line_ = line});
      at = end;
    } else {
      auto length = std::size_t{1};
      for (auto const each : {"...", "..", "==", "~=", "<=", ">=", "::", "//", "<<", ">>"}) {
        if (text.substr(at).starts_with(each)) {
          length = std::string_view{each}.size();
          break;
        }
      }
      out.push_back({.kind_ = token_kind::symbol, .text_ = std::string{text.substr(at, length)}, .line_ = line});
      at += length;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// the shape of a file

struct range {
  std::size_t begin_;
  std::size_t end_; // one past the last

  [[nodiscard]] auto size() const -> std::size_t {
    return end_ - begin_;
  }
};

class source {
  std::vector<token> _tokens;

public:
  explicit source(std::string_view text) : _tokens(tokens_of(text)) {
  }

  [[nodiscard]] auto size() const -> std::size_t {
    return _tokens.size();
  }
  [[nodiscard]] auto line(std::size_t at) const -> int {
    return at < _tokens.size() ? _tokens[at].line_ : 0;
  }
  [[nodiscard]] auto text(std::size_t at) const -> std::string_view {
    return at < _tokens.size() ? std::string_view{_tokens[at].text_} : std::string_view{};
  }
  // A symbol or a word of the language; never the content of a string.
  [[nodiscard]] auto is(std::size_t at, std::string_view word) const -> bool {
    return at < _tokens.size() && _tokens[at].kind_ != token_kind::string && _tokens[at].text_ == word;
  }
  [[nodiscard]] auto is_name(std::size_t at) const -> bool {
    return at < _tokens.size() && _tokens[at].kind_ == token_kind::name;
  }
  [[nodiscard]] auto is_string(std::size_t at) const -> bool {
    return at < _tokens.size() && _tokens[at].kind_ == token_kind::string;
  }
  [[nodiscard]] auto is_number(std::size_t at) const -> bool {
    return at < _tokens.size() && _tokens[at].kind_ == token_kind::number;
  }

  [[nodiscard]] auto opens(std::size_t at) const -> bool {
    return is(at, "(") || is(at, "{") || is(at, "[");
  }
  [[nodiscard]] auto closes(std::size_t at) const -> bool {
    return is(at, ")") || is(at, "}") || is(at, "]");
  }
  // Whether a block starts here: `for` and `while` open theirs with `do`.
  [[nodiscard]] auto starts_block(std::size_t at) const -> bool {
    return is(at, "function") || is(at, "if") || is(at, "do") || is(at, "repeat");
  }
  [[nodiscard]] auto ends_block(std::size_t at) const -> bool {
    return is(at, "end") || is(at, "until");
  }

  // The token that closes the bracket or block opened at @p at, or the end.
  [[nodiscard]] auto match(std::size_t at) const -> std::size_t {
    auto const block = starts_block(at);
    auto       depth = 0;
    for (auto i = at; i < size(); ++i) {
      if (block ? starts_block(i) : opens(i)) {
        ++depth;
      } else if ((block ? ends_block(i) : closes(i)) && --depth == 0) {
        return i;
      }
    }
    return size();
  }

  // The parts of @p within that commas (and, in a table, semicolons) separate at its own depth.
  [[nodiscard]] auto split(range within) const -> std::vector<range> {
    auto out   = std::vector<range>{};
    auto begun = within.begin_;
    auto depth = 0;
    for (auto i = within.begin_; i < within.end_; ++i) {
      if (opens(i) || starts_block(i)) {
        ++depth;
      } else if (closes(i) || ends_block(i)) {
        --depth;
      } else if (depth == 0 && (is(i, ",") || is(i, ";"))) {
        out.push_back({begun, i});
        begun = i + 1;
      }
    }
    if (begun < within.end_) {
      out.push_back({begun, within.end_});
    }
    return out;
  }

  // Whether @p at is the key of a table field written `name =`.
  [[nodiscard]] auto is_key(std::size_t at) const -> bool {
    if (!is_name(at) || !is(at + 1, "=") || at == 0 || !(is(at - 1, "{") || is(at - 1, ",") || is(at - 1, ";"))) {
      return false;
    }
    auto depth = 0;
    for (auto i = at; i-- > 0;) {
      if (closes(i) || ends_block(i)) {
        ++depth;
      } else if (opens(i) || starts_block(i)) {
        if (depth == 0) {
          return is(i, "{");
        }
        --depth;
      }
    }
    return false;
  }
};

// What a file does to the names it gives values to.
struct bindings {
  std::map<std::string, std::vector<std::size_t>, std::less<>> locals_; // where a `local name =` value begins
  std::set<std::string, std::less<>>                           other_;  // assigned otherwise, a parameter, a loop variable
  std::map<std::string, std::vector<std::size_t>, std::less<>> fields_; // where a `name.x =` or `name[x] =` has its `=`
};

auto bindings_of(source const& code) -> bindings {
  auto out = bindings{};
  for (auto i = std::size_t{0}; i < code.size(); ++i) {
    if (code.is(i, "function")) {
      auto at = i + 1;
      while (at < code.size() && !code.is(at, "(")) {
        ++at;
      }
      for (++at; at < code.size() && !code.is(at, ")"); ++at) {
        if (code.is_name(at)) {
          out.other_.emplace(code.text(at));
        }
      }
    } else if (code.is(i, "for")) {
      for (auto at = i + 1; at < code.size() && !code.is(at, "=") && !code.is(at, "in"); ++at) {
        if (code.is_name(at)) {
          out.other_.emplace(code.text(at));
        }
      }
    } else if (code.is(i, "=") && i > 0 && !code.is_key(i - 1) && !(i >= 2 && code.is(i - 2, "for"))) {
      // The list of what is assigned, read leftwards.
      auto const plain_local = i >= 2 && code.is_name(i - 1) && code.is(i - 2, "local");
      auto       at          = i - 1;
      while (true) {
        auto field = false;
        while (true) {
          if (code.is(at, "]")) {
            auto depth = 0;
            for (;; --at) {
              depth += code.is(at, "]") ? 1 : code.is(at, "[") ? -1 : 0;
              if (depth == 0 || at == 0) {
                break;
              }
            }
            field = true;
            if (at == 0) {
              break;
            }
            --at;
          } else if (code.is_name(at) && at >= 2 && code.is(at - 1, ".")) {
            field = true;
            at -= 2;
          } else {
            break;
          }
        }
        if (!code.is_name(at)) {
          break;
        }
        auto const name = std::string{code.text(at)};
        if (field) {
          out.fields_[name].push_back(i);
        } else if (plain_local) {
          out.locals_[name].push_back(i + 1);
        } else {
          out.other_.insert(name);
        }
        if (at < 2 || !code.is(at - 1, ",")) {
          break;
        }
        at -= 2;
      }
    }
  }
  return out;
}

struct file {
  std::string path_;
  source      code_;
  bindings    bound_;

  [[nodiscard]] auto where(std::size_t at) const -> std::string {
    return std::format("{}:{}", path_, code_.line(at));
  }
};

// Whether a call's options hold a field.
enum class field_state { unset, set, unknown };

// The state of @p field in the table constructor at @p at.
auto field_of_table(file const& in, std::size_t at, std::string_view field) -> field_state {
  auto const& code   = in.code_;
  auto const  end    = code.match(at);
  auto        result = field_state::unset;
  for (auto const entry : code.split({at + 1, end})) {
    auto value = std::optional<range>{};
    if (code.is_name(entry.begin_) && code.is(entry.begin_ + 1, "=")) {
      if (code.text(entry.begin_) == field) {
        value = range{entry.begin_ + 2, entry.end_};
      }
    } else if (code.is(entry.begin_, "[")) {
      auto const close = code.match(entry.begin_);
      if (code.is(close + 1, "=")) {
        if (!code.is_string(entry.begin_ + 1) || close != entry.begin_ + 2) {
          return field_state::unknown;
        }
        if (code.text(entry.begin_ + 1) == field) {
          value = range{close + 2, entry.end_};
        }
      }
    }
    if (value) {
      if (value->size() == 1 && code.is(value->begin_, "nil")) {
        result = field_state::unset;
      } else if (value->size() == 1 && code.is_string(value->begin_)) {
        result = field_state::set;
      } else {
        return field_state::unknown;
      }
    }
  }
  return result;
}

// Whether a binary operator or a suffix goes on from @p at, so what ends before it is not the whole value.
auto goes_on(source const& code, std::size_t at) -> bool {
  for (auto const each : {"or", "and", "..", ".", ":", "[", "(", "+", "-", "*", "/"}) {
    if (code.is(at, each)) {
      return true;
    }
  }
  return false;
}

// The state of @p field in the options written as @p given.
auto field_in(file const& in, range given, std::string_view field) -> field_state {
  auto const& code = in.code_;
  if (given.size() == 0 || (given.size() == 1 && code.is(given.begin_, "nil"))) {
    return field_state::unset;
  }
  if (code.is(given.begin_, "{") && code.match(given.begin_) + 1 == given.end_) {
    return field_of_table(in, given.begin_, field);
  }
  if (given.size() != 1 || !code.is_name(given.begin_)) {
    return field_state::unknown;
  }
  // A name: every value the file gives it must be a table, written there.
  auto const name  = code.text(given.begin_);
  auto const found = in.bound_.locals_.find(name);
  if (found == in.bound_.locals_.end() || in.bound_.other_.contains(name)) {
    return field_state::unknown;
  }
  if (auto const changed = in.bound_.fields_.find(name); changed != in.bound_.fields_.end()) {
    for (auto const equals : changed->second) {
      auto const last = equals - 1;
      // `name.other =` changes another field; anything else may change this one.
      if (!(code.is_name(last) && code.text(last) != field && code.is(last - 1, ".") && code.text(last - 2) == name)) {
        return field_state::unknown;
      }
    }
  }
  auto result = std::optional<field_state>{};
  for (auto const value : found->second) {
    if (!code.is(value, "{") || goes_on(code, code.match(value) + 1)) {
      return field_state::unknown;
    }
    auto const each = field_of_table(in, value, field);
    if (result && *result != each) {
      return field_state::unknown;
    }
    result = each;
  }
  return result.value_or(field_state::unknown);
}

// What the thunks of a parallel may return as options: a thunk is a function of no parameters.
struct thunk_options {
  bool found_{};
  bool set_{};
  bool unknown_{};
};

void read_thunks(file const& in, std::string_view field, thunk_options& out) {
  auto const& code  = in.code_;
  auto        stack = std::vector<std::size_t>{};
  for (auto i = std::size_t{0}; i < code.size(); ++i) {
    if (code.starts_block(i)) {
      stack.push_back(i);
      out.found_ = out.found_ || (code.is(i, "function") && code.is(i + 1, "(") && code.is(i + 2, ")"));
    } else if (code.ends_block(i) && !stack.empty()) {
      stack.pop_back();
    } else if (code.is(i, "return")) {
      auto const inner =
          std::ranges::find_if(stack.rbegin(), stack.rend(), [&](std::size_t at) { return code.is(at, "function"); });
      if (inner == stack.rend() || !code.is(*inner + 1, "(") || !code.is(*inner + 2, ")")) {
        continue;
      }
      auto end   = i + 1;
      auto depth = 0;
      for (; end < code.size(); ++end) {
        if (code.opens(end) || code.starts_block(end)) {
          ++depth;
        } else if (depth > 0 && (code.closes(end) || code.ends_block(end))) {
          --depth;
        } else if (depth == 0 && (code.is(end, "end") || code.is(end, "else") || code.is(end, "elseif") ||
                                  code.is(end, "until") || code.is(end, ";"))) {
          break;
        }
      }
      auto const values = code.split({i + 1, end});
      if (values.size() >= 2) {
        auto const state = field_in(in, values[1], field);
        out.set_         = out.set_ || state == field_state::set;
        out.unknown_     = out.unknown_ || state == field_state::unknown;
      } else if (values.size() == 1 && code.is(values[0].end_ - 1, ")") && !code.is(values[0].begin_, "(")) {
        out.unknown_ = true; // a call may return the options too
      }
    }
  }
}

// ---------------------------------------------------------------------------
// the reader

auto names_a_version(std::string_view text) -> bool {
  auto const at = text.rfind('@');
  if (at == std::string_view::npos || at == 0 || at + 1 == text.size()) {
    return false;
  }
  return std::ranges::all_of(text.substr(at + 1), is_digit) && std::ranges::all_of(text.substr(0, at), [](char c) {
           return is_digit(c) || (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-' || c == '/';
         });
}

class reader {
  change_list const& _list;
  reading            _out;
  std::vector<std::pair<std::string, std::string>>
      _thunked; // parallel-like calls, decided once every file is read: function, where

  void used(std::string tool, std::string where) {
    if (!std::ranges::contains(_out.uses_, tool, &use::tool_)) {
      _out.uses_.push_back({.tool_ = std::move(tool), .where_ = std::move(where)});
    }
  }

  void doubted(std::string why, std::string where, std::vector<std::string> kinds, std::vector<std::string> tools = {}) {
    _out.doubts_.push_back(
        {.why_ = std::move(why), .where_ = std::move(where), .kinds_ = std::move(kinds), .tools_ = std::move(tools)});
  }

  // The library is used in a way the text does not follow: any of its functions may be called.
  void lost(std::string why, std::string where) {
    auto tools = std::vector<std::string>{};
    for (auto const& [name, rules] : _list.library_) {
      for (auto const& rule : rules) {
        if (!std::ranges::contains(tools, rule.tool_)) {
          tools.push_back(rule.tool_);
        }
      }
    }
    doubted(std::move(why), std::move(where), {"library"}, std::move(tools));
  }

  // The arguments of a call whose function's name ends before @p at, or none when it is not a call.
  static auto arguments(source const& code, std::size_t at) -> std::optional<std::vector<range>> {
    if (code.is(at, "(")) {
      return code.split({at + 1, code.match(at)});
    }
    if (code.is(at, "{")) {
      return std::vector<range>{{at, code.match(at) + 1}};
    }
    if (code.is_string(at)) {
      return std::vector<range>{{at, at + 1}};
    }
    return std::nullopt;
  }

  // A member of the library named at @p at.
  void member(file const& in, std::size_t at) {
    auto const& code = in.code_;
    auto        name = std::string{code.text(at)};
    auto        next = at + 1;
    if (name == "tools") {
      if (!code.is(next, ".") || !code.is_name(next + 1)) {
        lost("the library's tools are passed around", in.where(at));
        return;
      }
      name += std::format(".{}", code.text(next + 1));
      next += 2;
    }
    if (code.is(next, "=")) {
      lost(std::format("wf.{} is replaced", name), in.where(at));
      return;
    }
    used("wf." + name, in.where(at));
    auto const found = _list.library_.find(name);
    if (found == _list.library_.end()) {
      return;
    }
    auto const given   = arguments(code, next);
    auto       thunked = false;
    auto       unread  = std::vector<std::string>{};
    for (auto const& rule : found->second) {
      if (rule.thunks_) {
        thunked = true;
      } else if (rule.argument_ == 0) {
        used(rule.tool_, in.where(at));
      } else if (!given) {
        unread.push_back(rule.tool_);
      } else {
        auto const index = static_cast<std::size_t>(rule.argument_ - 1);
        auto const value = index < given->size() ? (*given)[index] : range{0, 0};
        if (!rule.field_.empty()) {
          auto const state = field_in(in, value, rule.field_);
          if (state == field_state::unknown) {
            unread.push_back(rule.tool_);
          } else if ((state == field_state::set) == (rule.is_ == "set")) {
            used(rule.tool_, in.where(at));
          }
        } else if (value.size() == 0) {
          if (rule.is_ == "nil") {
            used(rule.tool_, in.where(at));
          }
        } else if (value.size() == 1 && (code.is_number(value.begin_) || code.is(value.begin_, "nil"))) {
          if (rule.is_ == code.text(value.begin_)) {
            used(rule.tool_, in.where(at));
          }
        } else {
          unread.push_back(rule.tool_);
        }
      }
    }
    if (thunked) {
      _thunked.emplace_back(name, in.where(at));
    }
    if (!unread.empty()) {
      doubted(std::format("the argument that decides what wf.{} calls is made at run time", name), in.where(at), {},
              std::move(unread));
    }
  }

  // Whether @p value names a tool where the text can be read: a string, a constant of the library, or a local name of one
  // string.
  static auto readable(file const& in, range value, std::set<std::string, std::less<>> const& aliases) -> bool {
    auto const& code = in.code_;
    if (value.size() == 1 && code.is_string(value.begin_)) {
      return true;
    }
    if (value.size() == 3 && aliases.contains(code.text(value.begin_)) && code.is(value.begin_ + 1, ".")) {
      return true;
    }
    if (value.size() != 1 || !code.is_name(value.begin_)) {
      return false;
    }
    auto const name  = code.text(value.begin_);
    auto const found = in.bound_.locals_.find(name);
    return found != in.bound_.locals_.end() && !in.bound_.other_.contains(name) &&
           std::ranges::all_of(found->second, [&](std::size_t at) { return code.is_string(at) && !goes_on(code, at + 1); });
  }

  // The names a file holds the library under; what else is done with `require` of it is read here.
  auto aliases_of(file const& in) -> std::set<std::string, std::less<>> {
    auto const& code    = in.code_;
    auto        aliases = std::set<std::string, std::less<>>{};
    for (auto i = std::size_t{0}; i < code.size(); ++i) {
      if (!code.is(i, "require") || (i > 0 && code.is(i - 1, "."))) {
        continue;
      }
      auto const bracket = code.is(i + 1, "(");
      auto const named   = bracket ? i + 2 : i + 1;
      auto const after   = bracket ? i + 4 : i + 2;
      if (!code.is_string(named) || (bracket && !code.is(i + 3, ")"))) {
        lost("require is given a name made at run time, or is passed around", in.where(i));
        continue;
      }
      if (code.text(named) != library_module) {
        continue;
      }
      used(std::string{library_module}, in.where(i));
      if (code.is(after, ".") && code.is_name(after + 1)) {
        member(in, after + 1);
      } else if (i >= 2 && code.is(i - 1, "=") && code.is_name(i - 2) && (i < 3 || !code.is(i - 3, ".")) && !code.is_key(i - 2) &&
                 !goes_on(code, after)) {
        aliases.emplace(code.text(i - 2));
      } else {
        lost("the library is passed around", in.where(i));
      }
    }
    return aliases;
  }

  void read(file const& in) {
    auto const& code    = in.code_;
    auto const  aliases = aliases_of(in);
    for (auto i = std::size_t{0}; i < code.size(); ++i) {
      if (code.is_string(i)) {
        if (names_a_version(code.text(i))) {
          used(std::string{code.text(i)}, in.where(i));
        }
        continue;
      }
      if (!code.is_name(i) || (i > 0 && (code.is(i - 1, ".") || code.is(i - 1, ":")))) {
        continue;
      }
      if (code.is_key(i)) {
        if (code.text(i) == "activity" || code.text(i) == "workflow") {
          auto depth = 0;
          auto end   = i + 2;
          for (; end < code.size(); ++end) {
            if (code.opens(end) || code.starts_block(end)) {
              ++depth;
            } else if (code.closes(end) || code.ends_block(end)) {
              if (depth-- == 0) {
                break;
              }
            } else if (depth == 0 && (code.is(end, ",") || code.is(end, ";"))) {
              break;
            }
          }
          if (!readable(in, {i + 2, end}, aliases)) {
            doubted(std::format("the {} a table names is made at run time", code.text(i)), in.where(i),
                    {code.text(i) == "activity" ? "activity" : "bundle"});
          }
        }
        continue;
      }
      if (aliases.contains(code.text(i))) {
        if (code.is(i + 1, "=") && code.is(i + 2, "require")) {
          continue;
        }
        if (code.is(i + 1, ".") && code.is_name(i + 2)) {
          member(in, i + 2);
        } else {
          lost("the library is passed around", in.where(i));
        }
      } else if (code.text(i) == "workflow") {
        engine_call(in, i, aliases);
      }
    }
  }

  // `workflow.…` at @p at.
  void engine_call(file const& in, std::size_t at, std::set<std::string, std::less<>> const& aliases) {
    auto const& code = in.code_;
    if (!code.is(at + 1, ".") || !code.is_name(at + 2)) {
      doubted("the engine's workflow table is passed around", in.where(at), {"activity", "bundle"});
      return;
    }
    auto const name     = code.text(at + 2);
    auto const activity = name == "activity" || name == "try_activity";
    auto const child    = name == "child" || name == "start" || name == "children";
    if (!activity && !child) {
      return;
    }
    auto const kind  = std::string{activity ? "activity" : "bundle"};
    auto const given = arguments(code, at + 3);
    if (!given || given->size() < 2) {
      doubted(std::format("workflow.{} is passed around", name), in.where(at), {kind});
      return;
    }
    auto const second = (*given)[1];
    if (name != "children") {
      if (!readable(in, second, aliases)) {
        doubted(std::format("the name workflow.{} takes is put together at run time", name), in.where(at), {kind});
      }
    } else if (!code.is(second.begin_, "{")) {
      // A table written here is read field by field; one held in a name is not.
      doubted("the children of workflow.children are described at run time", in.where(at), {kind});
    }
  }

public:
  explicit reader(change_list const& list) : _list(list) {
  }

  auto manifest(std::string_view text) -> std::expected<void, std::string> {
    auto const document = json::document::parse(text);
    if (!document || !document->root().get_object()) {
      return std::unexpected("bundle.json is not a JSON object");
    }
    auto const root  = document->root();
    auto const where = std::string{"bundle.json"};
    if (auto const form = root.at_key("schema_version").and_then([](json::value v) { return v.get<std::int64_t>(); })) {
      used(std::format("manifest@{}", *form), where);
    }
    if (auto const surface = root.at_key("engine_version").and_then([](json::value v) { return v.get<std::string_view>(); })) {
      used(std::string{*surface}, where);
    }
    for (auto const key : {"needs", "grants"}) {
      if (auto const list = root.at_key(key).and_then([](json::value v) { return v.get_array(); })) {
        for (auto const each : *list) {
          if (auto const name = each.at_key("capability").and_then([](json::value v) { return v.get<std::string_view>(); })) {
            used(std::string{*name}, where);
          }
        }
      }
    }
    if (auto const list = root.at_key("children").and_then([](json::value v) { return v.get_array(); })) {
      for (auto const each : *list) {
        auto const name = std::string{each.get<std::string_view>().value_or("")};
        _out.children_.push_back(name);
        if (name.contains('@')) {
          used(name, where);
          continue;
        }
        auto tools = std::vector<std::string>{};
        for (auto const& entry : _list.entries_) {
          if (entry.kind_ == "bundle" && entry.tool_.starts_with(name + "@")) {
            tools.push_back(entry.tool_);
          }
        }
        doubted(std::format("children names {} without a version", name), where, {}, std::move(tools));
      }
    }
    return {};
  }

  auto lua(std::span<lua_file const> files) -> reading {
    auto parsed = std::vector<file>{};
    for (auto const& each : files) {
      auto code  = source{each.text_};
      auto bound = bindings_of(code);
      parsed.push_back({.path_ = each.path_, .code_ = std::move(code), .bound_ = std::move(bound)});
    }
    for (auto const& each : parsed) {
      read(each);
    }
    for (auto const& [name, where] : _thunked) {
      auto unread = std::vector<std::string>{};
      for (auto const& rule : _list.library_.find(name)->second) {
        if (!rule.thunks_) {
          continue;
        }
        auto options = thunk_options{};
        for (auto const& each : parsed) {
          read_thunks(each, rule.field_, options);
        }
        if (options.unknown_ || !options.found_) {
          unread.push_back(rule.tool_);
        } else if (options.set_ == (rule.is_ == "set")) {
          used(rule.tool_, where);
        }
      }
      if (!unread.empty()) {
        doubted(std::format("the options of wf.{}'s calls are made at run time", name), where, {}, std::move(unread));
      }
    }
    return std::move(_out);
  }
};

// ---------------------------------------------------------------------------
// the library's own source

// The strings `wf.NAME = "…"` of the source.
auto constants_of(source const& code) -> std::map<std::string, std::string, std::less<>> {
  auto out = std::map<std::string, std::string, std::less<>>{};
  for (auto i = std::size_t{0}; i < code.size(); ++i) {
    if (code.is(i, "wf") && code.is(i + 1, ".") && code.is_name(i + 2) && code.is(i + 3, "=") && code.is_string(i + 4)) {
      out.emplace(code.text(i + 2), code.text(i + 4));
    }
  }
  return out;
}

// Each function of the source by name (`wf.` ones without it, and `tools.NAME`), with the tokens of its body.
auto functions_of(source const& code) -> std::map<std::string, std::pair<bool, range>, std::less<>> {
  auto out = std::map<std::string, std::pair<bool, range>, std::less<>>{};
  for (auto i = std::size_t{0}; i < code.size(); ++i) {
    if (code.is(i, "function") && code.is(i + 1, "wf") && code.is(i + 2, ".") && code.is_name(i + 3)) {
      out.emplace(code.text(i + 3), std::pair{true, range{i + 4, code.match(i)}});
    } else if (code.is(i, "function") && code.is_name(i + 1) && code.is(i + 2, "(")) {
      out.emplace(code.text(i + 1), std::pair{false, range{i + 2, code.match(i)}});
    } else if (code.is(i, "wf") && code.is(i + 1, ".") && code.is(i + 2, "tools") && code.is(i + 3, "=") && code.is(i + 4, "{")) {
      for (auto const entry : code.split({i + 5, code.match(i + 4)})) {
        if (code.is_name(entry.begin_)) {
          out.emplace(std::format("tools.{}", code.text(entry.begin_)), std::pair{true, entry});
        }
      }
    }
  }
  return out;
}

} // namespace

auto read_uses(std::string_view manifest, std::span<lua_file const> files, change_list const& list)
    -> std::expected<reading, std::string> {
  auto read = reader{list};
  if (auto done = read.manifest(manifest); !done) {
    return std::unexpected(std::move(done.error()));
  }
  return read.lua(files);
}

auto library_functions(std::string_view source_text) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& [name, body] : functions_of(source{source_text})) {
    if (body.first) {
      out.push_back("wf." + name);
    }
  }
  return out;
}

auto library_reaches(std::string_view source_text) -> std::map<std::string, std::set<std::string>, std::less<>> {
  auto const code      = source{source_text};
  auto const constants = constants_of(code);
  auto const functions = functions_of(code);
  auto       out       = std::map<std::string, std::set<std::string>, std::less<>>{};
  for (auto const& [name, body] : functions) {
    if (!body.first) {
      continue;
    }
    auto& reached = out[name];
    auto  seen    = std::set<std::string, std::less<>>{name};
    auto  next    = std::vector<range>{body.second};
    while (!next.empty()) {
      auto const within = next.back();
      next.pop_back();
      for (auto i = within.begin_; i < within.end_; ++i) {
        if (!code.is_name(i)) {
          continue;
        }
        auto const word = code.text(i);
        auto const ours = i >= 2 && code.is(i - 1, ".") && code.is(i - 2, "wf");
        if (ours && (word.ends_with("_ACTIVITY") || word.contains("_ACTIVITY_") || word.contains("CHILD_BUNDLE"))) {
          if (auto const found = constants.find(word); found != constants.end()) {
            reached.insert(found->second);
          }
          continue;
        }
        auto const called = functions.find(word);
        if (called != functions.end() && called->second.first == ours && (ours || !code.is(i - 1, ".")) &&
            seen.emplace(word).second) {
          next.push_back(called->second.second);
        }
      }
    }
  }
  return out;
}

} // namespace centurion::host::tool_changes
