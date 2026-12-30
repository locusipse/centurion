/// @file
/// @brief The tokenizer and the parser behind `centurion.host.lua_syntax`.
module;

module centurion.host.lua_syntax;

import std;

namespace centurion::host::lua_syntax {

namespace {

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
auto quoted(std::string_view text, std::size_t& at, int& line, bool& closed) -> std::string {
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
  closed = at < text.size() && text[at] == quote;
  ++at;
  return out;
}

auto lex(std::string_view text, std::string& broken) -> std::vector<token> {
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
    if (found == std::string_view::npos) {
      broken = std::format("line {}: a long bracket is not closed", line);
    }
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
      auto const begun  = line;
      auto       closed = false;
      auto       value  = quoted(text, at, line, closed);
      if (!closed) {
        broken = std::format("line {}: a string is not closed", begun);
      }
      out.push_back({.kind_ = token_kind::string, .text_ = std::move(value), .line_ = begun});
    } else if (auto const level = long_level(text, at); level >= 0) {
      auto const begun = line;
      auto       value = long_body(level);
      out.push_back({.kind_ = token_kind::string, .text_ = std::move(value), .line_ = begun});
    } else if (is_digit(c) || (c == '.' && at + 1 < text.size() && is_digit(text[at + 1]))) {
      auto const hexadecimal = text.substr(at).starts_with("0x") || text.substr(at).starts_with("0X");
      auto const exponent    = hexadecimal ? 'p' : 'e';
      auto       end         = at;
      while (end < text.size() && (is_word(text[end]) || text[end] == '.' ||
                                   ((text[end] == '+' || text[end] == '-') && end > at && (text[end - 1] | 0x20) == exponent))) {
        ++end;
      }
      out.push_back({.kind_ = token_kind::number, .text_ = std::string{text.substr(at, end - at)}, .line_ = line});
      at = end;
    } else if (is_word(c)) {
      auto end = at;
      while (end < text.size() && is_word(text[end])) {
        ++end;
      }
      out.push_back({.kind_ = token_kind::name, .text_ = std::string{text.substr(at, end - at)}, .line_ = line});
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

constexpr auto reserved = std::to_array<std::string_view>({"and",      "break",  "do",   "else", "elseif", "end",  "false", "for",
                                                           "function", "goto",   "if",   "in",   "local",  "nil",  "not",   "or",
                                                           "repeat",   "return", "then", "true", "until",  "while"});
constexpr auto binary   = std::to_array<std::string_view>(
    {"+", "-", "*", "/", "//", "^", "%", "&", "~", "|", ">>", "<<", "..", "<", "<=", ">", ">=", "==", "~=", "and", "or"});

// How deep expressions and blocks may nest.
constexpr auto deepest = 200;

class parser {
  std::vector<token> _tokens;
  std::size_t        _at{};
  tree               _tree;
  std::string        _broken;
  int                _depth{};
  // The declarations each name has in scope, the innermost last; -1 where `global` declared it.
  std::unordered_map<std::string, std::vector<int>> _names;
  std::vector<std::string>                          _scope;

  struct nesting {
    parser& self_;
    explicit nesting(parser& self) : self_(self) {
      if (++self_._depth > deepest) {
        self_.fail("it nests deeper than 200 levels");
      }
    }
    nesting(nesting const&)                    = delete;
    auto operator=(nesting const&) -> nesting& = delete;
    ~nesting() {
      --self_._depth;
    }
  };

  [[nodiscard]] auto line() const -> int {
    if (_tokens.empty()) {
      return 1;
    }
    return _tokens[std::min(_at, _tokens.size() - 1)].line_;
  }
  void fail(std::string_view why) {
    if (_broken.empty()) {
      _broken = std::format("line {}: {}", line(), why);
    }
    _at = _tokens.size();
  }
  [[nodiscard]] auto done() const -> bool {
    return _at >= _tokens.size();
  }
  // A symbol or a word of the language, never the content of a string.
  [[nodiscard]] auto is(std::string_view word, std::size_t ahead = 0) const -> bool {
    auto const at = _at + ahead;
    return at < _tokens.size() && _tokens[at].kind_ != token_kind::string && _tokens[at].text_ == word;
  }
  [[nodiscard]] auto is_string() const -> bool {
    return !done() && _tokens[_at].kind_ == token_kind::string;
  }
  [[nodiscard]] auto is_name(std::size_t ahead = 0) const -> bool {
    auto const at = _at + ahead;
    return at < _tokens.size() && _tokens[at].kind_ == token_kind::name && !std::ranges::contains(reserved, _tokens[at].text_);
  }
  auto take(std::string_view word) -> bool {
    if (!is(word)) {
      return false;
    }
    ++_at;
    return true;
  }
  void expect(std::string_view word) {
    if (!take(word)) {
      fail(std::format("`{}` is missing", word));
    }
  }
  auto name_text() -> std::string {
    if (!is_name()) {
      fail("a name is missing");
      return {};
    }
    return _tokens[_at++].text_;
  }

  auto make(node_kind kind, std::vector<int> kids = {}, std::string text = {}, bool flag = false) -> int {
    _tree.nodes_.push_back(
        {.kind_ = kind, .line_ = line(), .flag_ = flag, .text_ = std::move(text), .decl_ = -1, .kids_ = std::move(kids)});
    return static_cast<int>(_tree.nodes_.size() - 1);
  }
  auto at(int id) -> node& {
    return _tree.nodes_[static_cast<std::size_t>(id)];
  }
  void add(int to, int kid) {
    at(to).kids_.push_back(kid);
  }

  void declare(std::string const& name, int decl) {
    _names[name].push_back(decl);
    _scope.push_back(name);
  }
  void leave(std::size_t mark) {
    while (_scope.size() > mark) {
      _names[_scope.back()].pop_back();
      _scope.pop_back();
    }
  }
  auto reference(std::string name, int at_line) -> int {
    auto const found = _names.find(name);
    auto const decl  = found == _names.end() || found->second.empty() ? -1 : found->second.back();
    auto const out   = make(node_kind::name, {}, std::move(name));
    at(out).decl_    = decl;
    at(out).line_    = at_line;
    return out;
  }

  [[nodiscard]] auto block_ends() const -> bool {
    return done() || is("end") || is("else") || is("elseif") || is("until");
  }
  // The statements of a block; the caller closes the scope.
  auto statements() -> int {
    auto const within = nesting{*this};
    auto const out    = make(node_kind::block);
    while (!block_ends()) {
      if (auto const each = statement(); each >= 0) {
        add(out, each);
      }
    }
    return out;
  }
  auto block() -> int {
    auto const mark = _scope.size();
    auto const out  = statements();
    leave(mark);
    return out;
  }

  auto expressions() -> std::vector<int> {
    auto out = std::vector<int>{expression()};
    while (take(",")) {
      out.push_back(expression());
    }
    return out;
  }

  // A chain of operators is one node: what binds tighter does not matter to a reader of names.
  auto expression() -> int {
    auto const within = nesting{*this};
    auto       parts  = std::vector<int>{};
    while (true) {
      auto unary  = false;
      auto length = false;
      while (is("not") || is("-") || is("#") || is("~")) {
        length = length || is("#");
        unary  = true;
        ++_at;
      }
      auto part = simple();
      if (unary) {
        part = make(node_kind::operation, {part}, length ? "#" : "");
      }
      parts.push_back(part);
      if (done() || !std::ranges::any_of(binary, [&](std::string_view each) { return is(each); })) {
        break;
      }
      ++_at;
    }
    return parts.size() == 1 ? parts.front() : make(node_kind::operation, std::move(parts));
  }

  auto simple() -> int {
    if (done()) {
      fail("an expression is missing");
      return make(node_kind::nil);
    }
    if (is_string()) {
      auto const out = make(node_kind::string, {}, _tokens[_at].text_);
      ++_at;
      return out;
    }
    if (_tokens[_at].kind_ == token_kind::number) {
      auto const out = make(node_kind::number, {}, _tokens[_at].text_);
      ++_at;
      return out;
    }
    if (take("nil")) {
      return make(node_kind::nil);
    }
    if (is("true") || is("false")) {
      ++_at;
      return make(node_kind::boolean);
    }
    if (take("...")) {
      return make(node_kind::vararg);
    }
    if (take("function")) {
      return body(false);
    }
    if (is("{")) {
      return constructor();
    }
    return suffixed();
  }

  // Its levels are counted by the expressions in it.
  auto constructor() -> int {
    auto const out = make(node_kind::table);
    expect("{");
    while (!done() && !is("}")) {
      if (take("[")) {
        auto const key = expression();
        expect("]");
        expect("=");
        auto const value = expression();
        add(out, make(node_kind::field, {key, value}, {}, true));
      } else if (is_name() && is("=", 1)) {
        auto       name = name_text();
        auto const key  = make(node_kind::string, {}, std::move(name));
        expect("=");
        auto const value = expression();
        add(out, make(node_kind::field, {key, value}, {}, true));
      } else {
        auto const value = expression();
        add(out, make(node_kind::field, {value}));
      }
      if (!take(",") && !take(";")) {
        break;
      }
    }
    expect("}");
    return out;
  }

  auto arguments(int function, bool method, std::string name) -> int {
    auto kids = std::vector<int>{function};
    if (take("(")) {
      if (!is(")")) {
        for (auto const each : expressions()) {
          kids.push_back(each);
        }
      }
      expect(")");
    } else if (is("{")) {
      kids.push_back(constructor());
    } else if (is_string()) {
      kids.push_back(make(node_kind::string, {}, _tokens[_at].text_));
      ++_at;
    } else {
      fail("arguments are missing");
    }
    return make(node_kind::call, std::move(kids), std::move(name), method);
  }

  auto suffixed() -> int {
    auto out = 0;
    if (take("(")) {
      auto const inner = expression();
      expect(")");
      out = make(node_kind::paren, {inner});
    } else {
      auto const at_line = line();
      auto       name    = name_text();
      out                = reference(std::move(name), at_line);
    }
    // Each suffix hangs the tree a level deeper.
    for (auto count = 0; !done(); ++count) {
      if (_depth + count > deepest) {
        fail("it nests deeper than 200 levels");
        break;
      }
      if (take(".")) {
        auto       name = name_text();
        auto const key  = make(node_kind::string, {}, std::move(name));
        out             = make(node_kind::index, {out, key}, {}, true);
      } else if (take("[")) {
        auto const key = expression();
        expect("]");
        out = make(node_kind::index, {out, key});
      } else if (take(":")) {
        auto name = name_text();
        out       = arguments(out, true, std::move(name));
      } else if (is("(") || is("{") || is_string()) {
        out = arguments(out, false, {});
      } else {
        break;
      }
    }
    return out;
  }

  // `(parameters) block end`, after `function` and its name.
  auto body(bool method) -> int {
    auto const out            = make(node_kind::function);
    auto const mark           = _scope.size();
    auto const take_parameter = [&](std::string const& name) {
      auto const decl = make(node_kind::decl, {}, name);
      add(out, decl);
      declare(name, decl);
    };
    if (method) {
      take_parameter("self");
    }
    expect("(");
    while (!done() && !is(")")) {
      auto const variadic = take("...");
      if (!variadic || is_name()) {
        take_parameter(name_text());
      }
      if (!take(",")) {
        break;
      }
    }
    expect(")");
    auto const inner = statements();
    add(out, inner);
    expect("end");
    leave(mark);
    return out;
  }

  void attribute() {
    if (take("<")) {
      static_cast<void>(name_text());
      expect(">");
    }
  }

  // `local` or `global`, after the word.
  auto declaration(bool local) -> int {
    if (take("function")) {
      auto const at_line = line();
      auto       name    = name_text();
      auto const decl    = local ? make(node_kind::decl, {}, name) : -1;
      declare(name, decl);
      auto const target   = local ? decl : reference(name, at_line);
      auto const function = body(false);
      return make(local ? node_kind::local_function : node_kind::function_decl, {target, function});
    }
    attribute();
    if (!local && take("*")) {
      return -1;
    }
    auto names = std::vector<std::pair<std::string, int>>{};
    do {
      attribute();
      auto const at_line = line();
      auto       name    = name_text();
      attribute();
      names.emplace_back(std::move(name), at_line);
    } while (take(","));
    auto       values = take("=") ? expressions() : std::vector<int>{};
    auto const left   = make(node_kind::list);
    for (auto const& [name, at_line] : names) {
      auto const decl = local ? make(node_kind::decl, {}, name) : -1;
      declare(name, decl);
      add(left, local ? decl : reference(name, at_line));
    }
    if (!local && values.empty()) {
      return -1;
    }
    auto const right = make(node_kind::list, std::move(values));
    return make(local ? node_kind::local : node_kind::assign, {left, right});
  }

  auto loop() -> int {
    auto const out  = make(node_kind::control);
    auto const mark = _scope.size();
    auto       vars = std::vector<std::string>{name_text()};
    while (take(",")) {
      vars.push_back(name_text());
    }
    if (!take("=")) {
      expect("in");
    }
    for (auto const each : expressions()) {
      add(out, each);
    }
    for (auto const& name : vars) {
      auto const decl = make(node_kind::decl, {}, name);
      add(out, decl);
      declare(name, decl);
    }
    expect("do");
    auto const inner = statements();
    add(out, inner);
    expect("end");
    leave(mark);
    return out;
  }

  auto statement() -> int {
    if (take(";") || take("break")) {
      return -1;
    }
    if (take("::")) {
      static_cast<void>(name_text());
      expect("::");
      return -1;
    }
    if (take("goto")) {
      static_cast<void>(name_text());
      return -1;
    }
    if (take("do")) {
      auto const inner = block();
      expect("end");
      return make(node_kind::control, {inner});
    }
    if (take("while")) {
      auto const condition = expression();
      expect("do");
      auto const inner = block();
      expect("end");
      return make(node_kind::control, {condition, inner});
    }
    if (take("repeat")) {
      auto const mark  = _scope.size();
      auto const inner = statements();
      expect("until");
      auto const condition = expression();
      leave(mark);
      return make(node_kind::control, {inner, condition});
    }
    if (take("if")) {
      auto const out = make(node_kind::control);
      do {
        auto const condition = expression();
        add(out, condition);
        expect("then");
        auto const inner = block();
        add(out, inner);
      } while (take("elseif"));
      if (take("else")) {
        auto const inner = block();
        add(out, inner);
      }
      expect("end");
      return out;
    }
    if (take("for")) {
      return loop();
    }
    if (take("function")) {
      auto const at_line = line();
      auto       name    = name_text();
      auto       target  = reference(std::move(name), at_line);
      auto       method  = false;
      for (auto count = 0; !done() && (is(".") || is(":")); ++count) {
        if (count > deepest) {
          fail("it nests deeper than 200 levels");
          break;
        }
        method = is(":");
        ++_at;
        auto       member = name_text();
        auto const key    = make(node_kind::string, {}, std::move(member));
        target            = make(node_kind::index, {target, key}, {}, true);
        if (method) {
          break;
        }
      }
      auto const function = body(method);
      return make(node_kind::function_decl, {target, function});
    }
    if (take("local")) {
      return declaration(true);
    }
    // `global` is a word of Lua 5.5 only where a declaration follows.
    if (is("global") && (is_name(1) || is("function", 1) || is("*", 1) || is("<", 1))) {
      ++_at;
      return declaration(false);
    }
    if (take("return")) {
      auto values = block_ends() || is(";") ? std::vector<int>{} : expressions();
      static_cast<void>(take(";"));
      return make(node_kind::return_, std::move(values));
    }
    auto const first = suffixed();
    if (is("=") || is(",")) {
      auto const left = make(node_kind::list, {first});
      while (take(",")) {
        auto const next = suffixed();
        add(left, next);
      }
      expect("=");
      auto       values = expressions();
      auto const right  = make(node_kind::list, std::move(values));
      return make(node_kind::assign, {left, right});
    }
    if (at(first).kind_ != node_kind::call) {
      fail("this is not a statement");
    }
    return make(node_kind::call_statement, {first});
  }

public:
  explicit parser(std::vector<token> tokens) : _tokens(std::move(tokens)) {
  }

  auto read() -> std::expected<tree, std::string> {
    _tree.root_ = statements();
    if (!done()) {
      fail("this closes nothing");
    }
    if (!_broken.empty()) {
      return std::unexpected(std::move(_broken));
    }
    return std::move(_tree);
  }
};

} // namespace

auto tokens_of(std::string_view source) -> std::expected<std::vector<token>, std::string> {
  // As Lua counts lines: `\r`, `\n` and either pair of the two end one, also inside a comment and a long string.
  auto text = std::string{};
  text.reserve(source.size());
  for (auto at = std::size_t{0}; at < source.size(); ++at) {
    auto const c = source[at];
    if (c != '\r' && c != '\n') {
      text += c;
      continue;
    }
    if (at + 1 < source.size() && source[at + 1] == (c == '\r' ? '\n' : '\r')) {
      ++at;
    }
    text += '\n';
  }
  auto broken = std::string{};
  auto out    = lex(text, broken);
  if (!broken.empty()) {
    return std::unexpected(std::move(broken));
  }
  return out;
}

auto parse(std::string_view text) -> std::expected<tree, std::string> {
  auto tokens = tokens_of(text);
  if (!tokens) {
    return std::unexpected(std::move(tokens.error()));
  }
  return parser{std::move(*tokens)}.read();
}

} // namespace centurion::host::lua_syntax
