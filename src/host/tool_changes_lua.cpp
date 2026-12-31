/// @file
/// @brief Reads what a bundle's text uses: the manifest, and the Lua the entry and its modules hold, parsed and never run.
module;

module centurion.host.tool_changes;

import std;
import centurion.engine.json;
import centurion.host.lua_syntax;

namespace centurion::host::tool_changes {

namespace {

namespace json = engine::json;

using lua_syntax::token;
using lua_syntax::token_kind;

constexpr auto library_module = std::string_view{"centurion.workflow"};
// Where a bundle that carries the library's source has it, named as the module is.
constexpr auto library_copy = std::string_view{"centurion/workflow.lua"};

// The most one Lua file may hold.
constexpr auto largest_source = std::size_t{1} << 20U;

// The newest workflow surface this program serves.
constexpr auto newest_surface = 15;

// Globals through which code reaches what its text does not show.
constexpr auto reaching =
    std::to_array<std::string_view>({"_G", "_ENV", "load", "loadstring", "loadfile", "dofile", "package", "debug"});

// An argument or a value that is not there, and one that is made at run time.
constexpr auto absent = -1;
constexpr auto hidden = -2;

auto names_a_version(std::string_view text) -> bool {
  auto const at = text.rfind('@');
  if (at == std::string_view::npos || at == 0 || at + 1 == text.size()) {
    return false;
  }
  return std::ranges::all_of(text.substr(at + 1), [](char c) { return c >= '0' && c <= '9'; }) &&
         std::ranges::all_of(text.substr(0, at), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-' || c == '/';
         });
}

// A constant of the library, as `AGENT_ACTIVITY`.
auto is_constant(std::string_view name) -> bool {
  return std::ranges::all_of(name, [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; });
}

// A number literal as the list writes it: `2.0` and `0x2` are `2`.
auto whole(std::string_view text) -> std::optional<std::string> {
  auto const hexadecimal = text.starts_with("0x") || text.starts_with("0X");
  auto const digits      = hexadecimal ? text.substr(2) : text;
  auto       value       = 0.0;
  auto const done        = std::from_chars(digits.data(), digits.data() + digits.size(), value,
                                           hexadecimal ? std::chars_format::hex : std::chars_format::general);
  if (done.ec != std::errc{} || done.ptr != digits.data() + digits.size() || value != std::floor(value) || value > 1e9) {
    return std::nullopt;
  }
  return std::to_string(static_cast<long long>(value));
}

// What is read of one bundle, over its files.
class reader {
  change_list const&                            _list;
  reading                                       _out;
  std::set<std::string, std::less<>>            _used;
  std::set<std::pair<std::string, std::string>> _doubted;

public:
  explicit reader(change_list const& list) : _list(list) {
  }

  [[nodiscard]] auto list() const -> change_list const& {
    return _list;
  }
  auto take() -> reading {
    return std::move(_out);
  }
  void child(std::string name) {
    _out.children_.push_back(std::move(name));
  }

  void starts(std::string name, std::string where) {
    _out.starts_.push_back({.tool_ = std::move(name), .where_ = std::move(where)});
  }

  // A bundle's name without a version is whichever version is installed: it may be any the list names.
  void versionless(std::string_view name, std::string const& who, std::string const& where) {
    auto tools = std::vector<std::string>{};
    for (auto const& listed : list().entries_) {
      if (listed.kind_ == "bundle" && listed.tool_.starts_with(std::string{name} + "@")) {
        tools.push_back(listed.tool_);
      }
    }
    if (!tools.empty()) {
      doubted(std::format("{} names {} without a version", who, name), where, {}, std::move(tools));
    }
  }

  void used(std::string tool, std::string const& where) {
    if (_used.insert(tool).second) {
      _out.uses_.push_back({.tool_ = std::move(tool), .where_ = where});
    }
  }

  void doubted(std::string why, std::string where, std::vector<std::string> kinds, std::vector<std::string> tools = {}) {
    if (_doubted.emplace(where, why).second) {
      _out.doubts_.push_back(
          {.why_ = std::move(why), .where_ = std::move(where), .kinds_ = std::move(kinds), .tools_ = std::move(tools)});
    }
  }
};

enum class option_state { set, unset, unknown };

// One file's tree, read in the forms the guide lists; anything else is a doubt.
class file_reader {
  using node_kind = lua_syntax::node_kind;

  struct write {
    int key_;   // the key's node, or `absent` for a positional one
    int value_; // the value's node, or `hidden`
  };
  // A table held in a local: what is written into it, and where else its name stands.
  struct table_of {
    std::vector<write> writes_;
    std::vector<int>   others_;
  };
  struct pending {
    int                      decl_;
    bool                     frozen_; // nothing may be written into it
    std::string              where_;
    std::vector<std::string> kinds_;
    std::vector<std::string> tools_;
  };
  struct thunks_say {
    bool set_{};
    bool unset_{};
    bool unknown_{};
    bool always_{}; // one item surely sets the field
  };
  // What a thunk's own returns set.
  struct returns_say {
    thunks_say some_;
    bool       all_set_{};
  };
  enum class table_use { definition, request, tools, children, items, item };

  reader&                                             _into;
  lua_syntax::tree const&                             _tree;
  std::string                                         _path;
  std::vector<int>                                    _parent;
  std::map<int, std::vector<int>>                     _refs;     // by declaration
  std::map<int, int>                                  _init;     // the value a local is declared with
  std::set<int>                                       _aliases;  // declarations that hold the library
  std::set<int>                                       _bound;    // the `require` calls of those
  std::set<int>                                       _followed; // names that stand in a form that is read
  std::map<int, table_of>                             _tables;
  std::map<std::pair<int, std::string>, option_state> _states;
  std::map<int, thunks_say>                           _thunks;
  std::map<std::pair<int, std::string>, returns_say>  _returns;
  std::map<std::pair<int, std::string>, thunks_say>   _forwarded;
  std::set<std::pair<int, table_use>>                 _done;
  std::set<int>                                       _assigned;     // locals given another value
  std::set<int>                                       _thunk_locals; // locals that are thunks
  std::vector<int>                                    _own_tools;    // where `wf.tools.name` stands
  std::vector<std::size_t>                            _place;        // each node's place among its parent's
  std::vector<pending>                                _pending;
  std::set<int>                                       _asked;

  [[nodiscard]] auto at(int id) const -> lua_syntax::node const& {
    return _tree.nodes_[static_cast<std::size_t>(id)];
  }
  [[nodiscard]] auto kid(int id, std::size_t index) const -> int {
    return at(id).kids_[index];
  }
  [[nodiscard]] auto parent(int id) const -> int {
    return _parent[static_cast<std::size_t>(id)];
  }
  [[nodiscard]] auto is(int id, node_kind kind) const -> bool {
    return id >= 0 && at(id).kind_ == kind;
  }
  [[nodiscard]] auto where(int id) const -> std::string {
    return std::format("{}:{}", _path, id < 0 ? 1 : at(id).line_);
  }
  [[nodiscard]] auto global_name(int id, std::string_view name) const -> bool {
    return is(id, node_kind::name) && at(id).decl_ < 0 && at(id).text_ == name;
  }
  // A call of the language that gives exactly one value. A file that changes these names is doubted whole.
  [[nodiscard]] auto single(int id) const -> bool {
    if (!is(id, node_kind::call) || at(id).flag_) {
      return false;
    }
    auto const function = kid(id, 0);
    if (global_name(function, "tostring")) {
      return true;
    }
    if (!is(function, node_kind::index) || !at(function).flag_) {
      return false;
    }
    auto const  object = kid(function, 0);
    auto const& member = at(kid(function, 1)).text_;
    return (global_name(object, "table") && member == "concat") || (global_name(object, "string") && member == "format") ||
           (global_name(object, "json") && member == "encode");
  }
  [[nodiscard]] auto multiple(int id) const -> bool {
    return (is(id, node_kind::call) && !single(id)) || is(id, node_kind::vararg);
  }
  [[nodiscard]] auto plain(int id) const -> int {
    while (is(id, node_kind::paren)) {
      id = kid(id, 0);
    }
    return id;
  }

  // Whether @p id is given a value.
  [[nodiscard]] auto target(int id) const -> bool {
    auto const up = parent(id);
    if (is(up, node_kind::list)) {
      auto const statement = parent(up);
      return is(statement, node_kind::assign) && kid(statement, 0) == up;
    }
    return is(up, node_kind::function_decl) && kid(up, 0) == id;
  }
  // Whether something is written at @p id or at a field below it.
  [[nodiscard]] auto written(int id) const -> bool {
    while (is(parent(id), node_kind::index) && kid(parent(id), 0) == id) {
      id = parent(id);
    }
    return target(id);
  }
  [[nodiscard]] auto reassigned(int decl) const -> bool {
    return _assigned.contains(decl);
  }
  [[nodiscard]] auto declared_as(int decl) const -> int {
    auto const found = _init.find(decl);
    return found == _init.end() ? hidden : found->second;
  }
  // The object of `object.name` when @p id is one, else `absent`.
  [[nodiscard]] auto member_of(int id, std::string_view name) const -> int {
    if (!is(id, node_kind::index) || !at(id).flag_ || at(kid(id, 1)).text_ != name) {
      return absent;
    }
    return kid(id, 0);
  }
  [[nodiscard]] auto is_alias(int id) const -> bool {
    return is(id, node_kind::name) && _aliases.contains(at(id).decl_);
  }
  [[nodiscard]] auto own_tool(int id) const -> bool {
    return is(id, node_kind::index) && at(id).flag_ && member_of(kid(id, 0), "tools") >= 0 &&
           is_alias(member_of(kid(id, 0), "tools"));
  }
  [[nodiscard]] auto built_tool(int id) const -> bool {
    return is(id, node_kind::call) && !at(id).flag_ && is_alias(member_of(kid(id, 0), "tool"));
  }

  [[nodiscard]] auto library_tools() const -> std::vector<std::string> {
    auto out = std::set<std::string, std::less<>>{};
    for (auto const& [name, rules] : _into.list().library_) {
      for (auto const& rule : rules) {
        out.insert(rule.tool_);
      }
      out.insert("wf." + name);
    }
    return {out.begin(), out.end()};
  }
  // The library goes where the text does not follow it: any of its functions may be called.
  void lost(std::string why, int id) {
    _into.doubted(std::move(why), where(id), {"library"}, library_tools());
  }
  void anything(std::string why, int id) {
    _into.doubted(std::move(why), where(id), {"activity", "bundle", "library", "capability"});
  }
  void unnamed(std::string why, int id, std::string kind) {
    _into.doubted(std::move(why), where(id), {std::move(kind)});
  }

  void index_tree() {
    _parent.assign(_tree.nodes_.size(), -1);
    _place.assign(_tree.nodes_.size(), 0);
    for (auto id = 0; id < static_cast<int>(_tree.nodes_.size()); ++id) {
      auto const& each = at(id);
      for (auto i = std::size_t{0}; i < each.kids_.size(); ++i) {
        _parent[static_cast<std::size_t>(each.kids_[i])] = id;
        _place[static_cast<std::size_t>(each.kids_[i])]  = i;
      }
      if (each.kind_ == node_kind::name && each.decl_ >= 0) {
        _refs[each.decl_].push_back(id);
      }
    }
    for (auto const& [decl, refs] : _refs) {
      if (std::ranges::any_of(refs, [&](int ref) { return target(ref); })) {
        _assigned.insert(decl);
      }
    }
    for (auto id = 0; id < static_cast<int>(_tree.nodes_.size()); ++id) {
      if (at(id).kind_ == node_kind::decl && at(id).text_ == "_ENV") {
        all_ = true;
        anything("`_ENV` is declared, which changes what a global name means", id);
      }
      if (at(id).kind_ == node_kind::local_function) {
        _init[kid(id, 0)] = kid(id, 1);
      }
      if (at(id).kind_ != node_kind::local) {
        continue;
      }
      auto const& names  = at(kid(id, 0)).kids_;
      auto const& values = at(kid(id, 1)).kids_;
      for (auto i = std::size_t{0}; i < names.size(); ++i) {
        _init[names[i]] = i < values.size() ? values[i] : !values.empty() && multiple(values.back()) ? hidden : absent;
      }
      // The one form the library is held in: `local name = require("centurion.workflow")`.
      if (names.size() == 1 && values.size() == 1 && required(values[0]) == library_module) {
        _aliases.insert(names[0]);
        _bound.insert(values[0]);
      }
    }
  }

  // The module of `require("module")`, else empty.
  [[nodiscard]] auto required(int id) const -> std::string_view {
    if (!is(id, node_kind::call) || at(id).flag_ || at(id).kids_.size() != 2 || !is(kid(id, 1), node_kind::string)) {
      return {};
    }
    auto const function = kid(id, 0);
    if (!is(function, node_kind::name) || at(function).decl_ >= 0 || at(function).text_ != "require") {
      return {};
    }
    return at(kid(id, 1)).text_;
  }

  // Argument @p number of a call, from 1.
  [[nodiscard]] auto argument(int call, int number) const -> int {
    auto const& kids  = at(call).kids_;
    auto const  count = static_cast<int>(kids.size()) - 1;
    if (number <= count) {
      return kids[static_cast<std::size_t>(number)];
    }
    return count > 0 && multiple(kids.back()) ? hidden : absent;
  }

  // ---- tables ---------------------------------------------------------------------------------------------------

  // What the local @p decl holds is written into, as far as its own name shows.
  auto table_at(int decl) -> table_of const& {
    if (auto const found = _tables.find(decl); found != _tables.end()) {
      return found->second;
    }
    auto out = table_of{};
    if (auto const made = declared_as(decl); is(made, node_kind::table)) {
      fields_of(made, out.writes_);
    }
    if (auto const refs = _refs.find(decl); refs != _refs.end()) {
      for (auto const ref : refs->second) {
        auto const up = parent(ref);
        if (is(up, node_kind::index) && kid(up, 0) == ref && target(up)) {
          // `function t.name()` writes too; what it writes is not read.
          auto value = hidden;
          if (auto const left = parent(up); is(left, node_kind::list)) {
            auto const& values = at(kid(parent(left), 1)).kids_;
            auto const  place  = _place[static_cast<std::size_t>(up)];
            value              = place < values.size() ? values[place] : hidden;
          }
          out.writes_.push_back({.key_ = kid(up, 1), .value_ = value});
        } else if (is(up, node_kind::operation) && at(up).text_ == "#") {
          continue;
        } else if (is(up, node_kind::call) && !at(up).flag_ && at(up).kids_.size() >= 3 && kid(up, 1) == ref &&
                   inserts(kid(up, 0))) {
          out.writes_.push_back({.key_ = absent, .value_ = at(up).kids_.back()});
        } else if (!read_by_ipairs(ref)) {
          out.others_.push_back(ref);
        }
      }
    }
    return _tables.emplace(decl, std::move(out)).first->second;
  }
  // `for i, value in ipairs(t)` where `value` is only asked for its fields: nothing in `t` changes by it.
  [[nodiscard]] auto read_by_ipairs(int ref) const -> bool {
    auto const call = parent(ref);
    auto const loop = is(call, node_kind::call) ? parent(call) : absent;
    if (!is(loop, node_kind::control) || at(call).flag_ || !global_name(kid(call, 0), "ipairs") || at(call).kids_.size() != 2 ||
        at(loop).kids_.size() < 3 || kid(loop, 0) != call || !is(kid(loop, 1), node_kind::decl)) {
      return false;
    }
    auto const value = kid(loop, 2);
    if (!is(value, node_kind::decl)) {
      return true;
    }
    auto const refs = _refs.find(value);
    return refs == _refs.end() || std::ranges::all_of(refs->second, [&](int each) {
             auto const up = parent(each);
             return is(up, node_kind::index) && kid(up, 0) == each && at(up).flag_ && !written(up);
           });
  }

  // Whether the table @p id names has been read for @p use already: what it holds is read once, however often it is given.
  auto again(int id, table_use use) -> bool {
    id = plain(id);
    if (!is(id, node_kind::name) || at(id).decl_ < 0 || _done.emplace(at(id).decl_, use).second) {
      return false;
    }
    _followed.insert(id);
    return true;
  }

  [[nodiscard]] auto inserts(int function) const -> bool {
    auto const object = member_of(function, "insert");
    return is(object, node_kind::name) && at(object).decl_ < 0 && at(object).text_ == "table";
  }
  void fields_of(int table, std::vector<write>& out) const {
    for (auto const field : at(table).kids_) {
      out.push_back(at(field).flag_ ? write{.key_ = kid(field, 0), .value_ = kid(field, 1)}
                                    : write{.key_ = absent, .value_ = kid(field, 0)});
    }
  }

  // What is written into the table @p id names, when it is one written here or held in a local that is not given another
  // value. Where else that local's name stands is looked at once every form has been read.
  auto writes_of(int id, std::vector<write>& made, std::vector<std::string> const& kinds, std::vector<std::string> const& tools,
                 bool frozen = false) -> std::vector<write> const* {
    id = plain(id);
    if (is(id, node_kind::table)) {
      fields_of(id, made);
      return &made;
    }
    if (!is(id, node_kind::name) || at(id).decl_ < 0 || reassigned(at(id).decl_)) {
      return nullptr;
    }
    auto const decl = at(id).decl_;
    auto const init = declared_as(decl);
    if (!frozen && !is(init, node_kind::table)) {
      return nullptr;
    }
    _followed.insert(id);
    if (_asked.insert(decl).second) {
      _pending.push_back({.decl_ = decl, .frozen_ = frozen, .where_ = where(id), .kinds_ = kinds, .tools_ = tools});
    }
    return &table_at(decl).writes_;
  }

  // Whether the options @p id set @p field.
  auto state(int id, std::string const& field, std::vector<std::string> const& tools) -> option_state {
    if (id == absent || is(plain(id), node_kind::nil)) {
      return option_state::unset;
    }
    if (id == hidden) {
      return option_state::unknown;
    }
    auto const decl = is(plain(id), node_kind::name) ? at(plain(id)).decl_ : -1;
    if (decl >= 0) {
      if (auto const found = _states.find({decl, field}); found != _states.end()) {
        _followed.insert(plain(id));
        return found->second;
      }
    }
    auto       made   = std::vector<write>{};
    auto const writes = writes_of(id, made, {}, tools);
    auto       out    = option_state::unknown;
    if (writes != nullptr) {
      out = option_state::unset;
      // A field the constructor writes is there; one written later may be written on one path only.
      auto const source = is(plain(id), node_kind::table) ? plain(id) : declared_as(decl);
      auto       first  = std::vector<write>{};
      fields_of(source, first);
      auto const count = first.size();
      for (auto i = std::size_t{0}; i < writes->size() && out != option_state::unknown; ++i) {
        auto const [key, value] = (*writes)[i];
        if (key == absent || is(key, node_kind::number)) {
          continue;
        }
        if (!is(key, node_kind::string)) {
          out = option_state::unknown;
        } else if (at(key).text_ == field) {
          if (i < count && is(value, node_kind::string)) {
            out = option_state::set;
          } else if (!is(value, node_kind::nil) || out == option_state::set) {
            out = option_state::unknown;
          }
        }
      }
    }
    if (decl >= 0) {
      _states.emplace(std::pair{decl, field}, out);
    }
    return out;
  }

  // ---- names ----------------------------------------------------------------------------------------------------

  // Whether the value @p id is a tool's name the text shows: a string, a constant of the library, or a local of one of them.
  [[nodiscard]] auto shown(int id) const -> bool {
    id = plain(id);
    if (is(id, node_kind::name) && at(id).decl_ >= 0 && !reassigned(at(id).decl_)) {
      id = declared_as(at(id).decl_);
    }
    if (is(id, node_kind::string)) {
      return true;
    }
    if (!is(id, node_kind::index) || !at(id).flag_ || !is_alias(kid(id, 0))) {
      return false;
    }
    auto const& name = at(kid(id, 1)).text_;
    return is_constant(name) && _into.list().library_.contains(name);
  }

  // A child that a shown string names without a version.
  void child_named(int id, int call) {
    id = plain(id);
    if (is(id, node_kind::name) && at(id).decl_ >= 0 && !reassigned(at(id).decl_)) {
      id = declared_as(at(id).decl_);
    }
    if (is(id, node_kind::string) && !at(id).text_.contains('@')) {
      _into.versionless(at(id).text_, "the Lua", where(call));
    } else if (is(id, node_kind::string)) {
      _into.starts(at(id).text_, where(call));
    }
  }

  // The writes of a table that describes a tool or a child, keyed @p key.
  void named_in(std::vector<write> const& writes, std::string_view key, int call, std::string const& kind) {
    for (auto const& each : writes) {
      if (each.key_ == absent || is(each.key_, node_kind::number)) {
        continue;
      }
      if (!is(each.key_, node_kind::string)) {
        unnamed("a table's key is made at run time", call, kind);
      } else if (at(each.key_).text_ == key &&
                 (each.value_ == hidden || (!shown(each.value_) && !is(each.value_, node_kind::nil)))) {
        unnamed(std::format("the {} a table names is made at run time", key), call, kind);
      } else if (at(each.key_).text_ == key && key == "workflow" && each.value_ >= 0) {
        child_named(each.value_, call);
      }
    }
  }

  void definition(int id, int call) {
    if (id >= 0 && again(id, table_use::definition)) {
      return;
    }
    auto made = std::vector<write>{};
    if (id >= 0) {
      if (auto const writes = writes_of(id, made, {"activity"}, {})) {
        named_in(*writes, "activity", call, "activity");
        return;
      }
    }
    unnamed("what a tool definition names is not written where it is read", call, "activity");
  }

  void tools_of_loop(int list, int call) {
    if (list >= 0 && (is(plain(list), node_kind::nil) || again(list, table_use::tools))) {
      return;
    }
    auto made   = std::vector<write>{};
    auto writes = list >= 0 ? writes_of(list, made, {"activity"}, {}) : nullptr;
    if (writes == nullptr) {
      unnamed("the tools of a loop are not written where they are read", call, "activity");
      return;
    }
    for (auto const& each : *writes) {
      auto const value = each.value_ >= 0 ? plain(each.value_) : each.value_;
      if (value >= 0 && (own_tool(value) || built_tool(value))) {
        _followed.insert(value);
        continue;
      }
      if (is(value, node_kind::name) && at(value).decl_ >= 0) {
        auto const init = declared_as(at(value).decl_);
        if (init >= 0 && (own_tool(init) || built_tool(init))) {
          auto none = std::vector<write>{};
          if (writes_of(value, none, {"activity"}, {}, true) != nullptr) {
            _followed.insert(init);
            continue;
          }
        }
      }
      definition(value, call);
    }
  }

  void request_of_loop(int id, int call) {
    if (id >= 0 && again(id, table_use::request)) {
      return;
    }
    auto made   = std::vector<write>{};
    auto writes = id >= 0 ? writes_of(id, made, {"activity"}, {}) : nullptr;
    if (writes == nullptr) {
      unnamed("what a tool loop is given is not written where it is read", call, "activity");
      return;
    }
    for (auto const& each : *writes) {
      if (each.key_ == absent || is(each.key_, node_kind::number)) {
        continue;
      }
      if (!is(each.key_, node_kind::string)) {
        unnamed("a table's key is made at run time", call, "activity");
      } else if (at(each.key_).text_ == "tools") {
        tools_of_loop(each.value_, call);
      }
    }
  }

  void items_of(int id, int call) {
    if (id >= 0 && again(id, table_use::items)) {
      return;
    }
    auto made   = std::vector<write>{};
    auto writes = id >= 0 ? writes_of(id, made, {"bundle"}, {}) : nullptr;
    if (writes == nullptr) {
      unnamed("the items of workflow.children are described at run time", call, "bundle");
      return;
    }
    for (auto const& each : *writes) {
      if (each.value_ >= 0 && again(each.value_, table_use::item)) {
        continue;
      }
      auto item   = std::vector<write>{};
      auto fields = each.value_ >= 0 ? writes_of(each.value_, item, {"bundle"}, {}) : nullptr;
      if (fields == nullptr) {
        unnamed("an item of workflow.children is described at run time", call, "bundle");
      } else {
        named_in(*fields, "workflow", call, "bundle");
      }
    }
  }

  void engine_call(int call, std::string_view member) {
    auto const activity = member == "activity" || member == "try_activity";
    auto const kind     = std::string{activity ? "activity" : "bundle"};
    auto const second   = argument(call, 2);
    if (member != "children") {
      if (second == hidden || (second >= 0 && !shown(second))) {
        unnamed(std::format("the name workflow.{} takes is put together at run time", member), call, kind);
      } else if (!activity && second >= 0) {
        child_named(second, call);
      }
      return;
    }
    if (second >= 0 && again(second, table_use::children)) {
      return;
    }
    auto made   = std::vector<write>{};
    auto writes = second >= 0 ? writes_of(second, made, {"bundle"}, {}) : nullptr;
    if (writes == nullptr) {
      unnamed("the children of workflow.children are described at run time", call, kind);
      return;
    }
    named_in(*writes, "workflow", call, kind);
    for (auto const& each : *writes) {
      if (is(each.key_, node_kind::string) && at(each.key_).text_ == "items") {
        items_of(each.value_, call);
      }
    }
  }

  // ---- the library ----------------------------------------------------------------------------------------------

  static void add(thunks_say& to, option_state said) {
    to.set_     = to.set_ || said == option_state::set;
    to.unset_   = to.unset_ || said == option_state::unset;
    to.unknown_ = to.unknown_ || said == option_state::unknown;
  }

  // What the returns of one function set; those of a function inside it are not its own.
  auto returns_of(int function, std::string const& field, std::vector<std::string> const& tools) -> returns_say const& {
    if (auto const found = _returns.find({function, field}); found != _returns.end()) {
      return found->second;
    }
    auto out    = returns_say{};
    auto others = false;
    auto next   = std::vector<int>{at(function).kids_.back()};
    while (!next.empty()) {
      auto const id = next.back();
      next.pop_back();
      if (at(id).kind_ == node_kind::return_) {
        auto const& values = at(id).kids_;
        if (values.empty()) {
          continue;
        }
        auto const options = values.size() > 1 ? values[1] : multiple(values[0]) ? hidden : absent;
        auto const said    = state(options, field, tools);
        add(out.some_, said);
        others = others || said != option_state::set;
      } else if (at(id).kind_ != node_kind::function) {
        next.insert(next.end(), at(id).kids_.begin(), at(id).kids_.end());
      }
    }
    out.all_set_ = out.some_.set_ && !others;
    return _returns.emplace(std::pair{function, field}, out).first->second;
  }

  // What the options the functions in @p list return set.
  auto thunks_of(int list, std::string const& field, std::vector<std::string> const& tools) -> thunks_say {
    auto const decl = list >= 0 && is(plain(list), node_kind::name) ? at(plain(list)).decl_ : -1;
    if (decl >= 0) {
      if (auto const found = _thunks.find(decl); found != _thunks.end()) {
        _followed.insert(plain(list));
        return found->second;
      }
    }
    auto out     = thunks_say{};
    auto made    = std::vector<write>{};
    auto writes  = list >= 0 ? writes_of(list, made, {}, tools) : nullptr;
    out.unknown_ = writes == nullptr;
    // An item written in the constructor is there, unless something is later written under a key.
    auto const keyed  = writes != nullptr && std::ranges::any_of(*writes, [](write const& each) { return each.key_ != absent; });
    auto const source = decl >= 0 ? declared_as(decl) : list >= 0 ? plain(list) : absent;
    auto const sure   = !keyed && is(source, node_kind::table) ? at(source).kids_.size() : std::size_t{0};
    for (auto i = std::size_t{0}; writes != nullptr && i < writes->size(); ++i) {
      auto const item     = (*writes)[i].value_;
      auto       function = item;
      if (is(item, node_kind::name) && at(item).decl_ >= 0 && !reassigned(at(item).decl_)) {
        function = declared_as(at(item).decl_);
      }
      if (!is(function, node_kind::function)) {
        out.unknown_ = true;
        continue;
      }
      if (function != item) {
        _followed.insert(item);
        _thunk_locals.insert(at(item).decl_);
      }
      auto const& said = returns_of(function, field, tools);
      out.set_         = out.set_ || said.some_.set_;
      out.unset_       = out.unset_ || said.some_.unset_;
      out.unknown_     = out.unknown_ || said.some_.unknown_;
      out.always_      = out.always_ || (i < sure && said.all_set_);
    }
    if (decl >= 0) {
      _thunks.emplace(decl, out);
    }
    return out;
  }

  // A parameter that a local function hands to the library and does nothing else with, as the translator's `js_agent` does:
  // what is given at each call of the function is what is handed on.
  auto forwarded(int value, std::string const& field, std::vector<std::string> const& tools) -> std::optional<thunks_say> {
    if (value < 0 || !is(plain(value), node_kind::name) || at(plain(value)).decl_ < 0) {
      return std::nullopt;
    }
    auto const parameter = at(plain(value)).decl_;
    if (auto const found = _forwarded.find({parameter, field}); found != _forwarded.end()) {
      return found->second;
    }
    auto const function  = parent(parameter);
    auto const statement = is(function, node_kind::function) ? parent(function) : absent;
    // Few parameters, so that each call is looked at a few times at most.
    if (!is(statement, node_kind::local_function) || at(function).kids_.size() > 9 || _refs[parameter].size() != 1) {
      return std::nullopt;
    }
    auto const name = kid(statement, 0);
    if (reassigned(name)) {
      return std::nullopt;
    }
    auto const  number = static_cast<int>(_place[static_cast<std::size_t>(parameter)]) + 1;
    auto        out    = thunks_say{};
    auto const& refs   = _refs[name];
    // A function nobody calls here may be called by a name the text does not show.
    if (refs.empty()) {
      return std::nullopt;
    }
    for (auto const ref : refs) {
      auto const call = parent(ref);
      if (!is(call, node_kind::call) || at(call).flag_ || kid(call, 0) != ref) {
        return std::nullopt;
      }
      add(out, state(argument(call, number), field, tools));
    }
    _forwarded.emplace(std::pair{parameter, field}, out);
    return out;
  }

  // A call of `wf.name`.
  void library_call(std::string const& name, int call) {
    if (name == "tool") {
      definition(argument(call, 1), call);
    } else if (name == "tool_loop") {
      request_of_loop(argument(call, 1), call);
    }
    auto const found = _into.list().library_.find(name);
    if (found == _into.list().library_.end()) {
      return;
    }
    auto tools = std::vector<std::string>{"wf." + name};
    for (auto const& rule : found->second) {
      tools.push_back(rule.tool_);
    }
    auto unread = std::vector<std::string>{};
    for (auto const& rule : found->second) {
      if (rule.thunks_) {
        auto const said = thunks_of(argument(call, 1), rule.field_, tools);
        // One child is started for all the items: what one item surely sets holds for the whole list, and what cannot be
        // seen could set it.
        if (rule.is_ == "set" ? said.set_ : said.unset_ && !said.unknown_ && !said.always_) {
          _into.used(rule.tool_, where(call));
        }
        if (said.unknown_ && !said.always_) {
          unread.push_back(rule.tool_);
        }
      } else if (rule.argument_ == 0) {
        _into.used(rule.tool_, where(call));
      } else if (!rule.field_.empty()) {
        auto const value = argument(call, rule.argument_);
        auto       said  = forwarded(value, rule.field_, tools);
        if (!said) {
          said.emplace();
          add(*said, state(value, rule.field_, tools));
        }
        if (rule.is_ == "set" ? said->set_ : said->unset_) {
          _into.used(rule.tool_, where(call));
        }
        if (said->unknown_) {
          unread.push_back(rule.tool_);
        }
      } else {
        auto const value = argument(call, rule.argument_);
        auto       text  = std::optional<std::string>{};
        if (value == absent || is(value, node_kind::nil)) {
          text = "nil";
        } else if (is(value, node_kind::number)) {
          text = whole(at(value).text_);
        }
        if (!text) {
          unread.push_back(rule.tool_);
        } else if (*text == rule.is_) {
          _into.used(rule.tool_, where(call));
        }
      }
    }
    if (!unread.empty()) {
      unread.push_back("wf." + name);
      _into.doubted(std::format("the argument that decides what wf.{} calls is made at run time", name), where(call), {},
                    std::move(unread));
    }
  }

  // A name that holds the library.
  void library_name(int ref) {
    auto const up = parent(ref);
    if (target(ref)) {
      lost("the library's name is given another value", ref);
      return;
    }
    if (!is(up, node_kind::index) || kid(up, 0) != ref || !at(up).flag_) {
      lost("the library is passed around", ref);
      return;
    }
    if (written(up)) {
      lost("the library is changed", ref);
      return;
    }
    auto name   = at(kid(up, 1)).text_;
    auto member = up;
    if (name == "tools") {
      member = parent(up);
      if (!is(member, node_kind::index) || kid(member, 0) != up || !at(member).flag_) {
        lost("the library's tools are passed around", ref);
        return;
      }
      name += "." + at(kid(member, 1)).text_;
    }
    _into.used("wf." + name, where(ref));
    if (name.starts_with("tools.")) {
      _own_tools.push_back(member);
    }
    if (is_constant(name) || name.starts_with("tools.")) {
      // A value that is read, wherever it goes.
      if (auto const found = _into.list().library_.find(name); found != _into.list().library_.end()) {
        for (auto const& rule : found->second) {
          _into.used(rule.tool_, where(ref));
        }
      }
      return;
    }
    auto const call = parent(member);
    if (!is(call, node_kind::call) || at(call).flag_ || kid(call, 0) != member) {
      lost(std::format("wf.{} is held or passed on", name), ref);
      return;
    }
    library_call(name, call);
  }

  // ---- globals --------------------------------------------------------------------------------------------------

  void engine_table(int ref) {
    auto const up = parent(ref);
    if (!is(up, node_kind::index) || kid(up, 0) != ref || !at(up).flag_) {
      _into.doubted("the engine's workflow table is passed around", where(ref), {"activity", "bundle"});
      return;
    }
    if (written(up)) {
      _into.doubted("the engine's workflow table is changed", where(ref), {"activity", "bundle"});
      return;
    }
    auto const& member = at(kid(up, 1)).text_;
    if (member != "activity" && member != "try_activity" && member != "child" && member != "start" && member != "children") {
      return;
    }
    auto const call = parent(up);
    if (!is(call, node_kind::call) || at(call).flag_ || kid(call, 0) != up) {
      _into.doubted(std::format("workflow.{} is held or passed on", member), where(ref),
                    {member.ends_with("activity") ? "activity" : "bundle"});
      return;
    }
    engine_call(call, member);
  }

  void capability_table(int ref) {
    auto const up   = parent(ref);
    auto const call = is(up, node_kind::index) && member_of(up, "call") == ref ? parent(up) : absent;
    if (is(call, node_kind::call) && !at(call).flag_ && kid(call, 0) == up && is(argument(call, 1), node_kind::string)) {
      _into.used(at(argument(call, 1)).text_, where(ref));
      return;
    }
    unnamed("a capability is called by a name made at run time", ref, "capability");
  }

  // Whether the name @p ref is called on a table that the file writes itself.
  [[nodiscard]] auto of_a_table(int ref) const -> bool {
    auto const call = parent(ref);
    if (!is(call, node_kind::call) || at(call).flag_ || kid(call, 0) != ref) {
      return false;
    }
    auto value = argument(call, 1);
    if (value < 0) {
      return false;
    }
    value = plain(value);
    if (is(value, node_kind::name) && at(value).decl_ >= 0 && !reassigned(at(value).decl_)) {
      value = declared_as(at(value).decl_);
    }
    return is(value, node_kind::table);
  }

public:
  std::vector<std::pair<std::string, std::string>> modules_; // what is required, and where
  bool                                             all_{};   // a module may be required that the text does not name

  file_reader(reader& into, lua_syntax::tree const& tree, std::string path) : _into(into), _tree(tree), _path(std::move(path)) {
  }

  void global(int id) {
    auto const& name = at(id).text_;
    if (name == "require") {
      auto const module = required(parent(id));
      if (module.empty() || kid(parent(id), 0) != id) {
        all_ = true;
        anything("require is passed around, or given a name made at run time", id);
      } else if (module == library_module) {
        _into.used(std::string{library_module}, where(id));
        if (!_bound.contains(parent(id))) {
          lost("the library is not held in a local of its own", id);
        }
      } else if (module == "centurion.eval") {
        anything("centurion.eval is required", id);
      } else {
        modules_.emplace_back(module, where(id));
      }
    } else if (std::ranges::contains(reaching, name)) {
      all_ = true;
      anything(std::format("`{}` reaches what the check does not follow", name), id);
    } else if (name == "workflow") {
      engine_table(id);
    } else if (name == "capability") {
      capability_table(id);
    } else if (name == "getmetatable" && !of_a_table(id)) {
      // The metatable of a string is the string library itself: through it, what string.format gives can be changed.
      anything("`getmetatable` reaches the functions of strings, unless it is given a table the file writes", id);
    } else if (name == "table" || name == "string" || name == "json") {
      auto const up = parent(id);
      if (!is(up, node_kind::index) || kid(up, 0) != id || !at(up).flag_ || written(up)) {
        anything(std::format("`{}` is passed around or changed", name), id);
      }
    } else if ((name == "tostring" || name == "ipairs") && written(id)) {
      anything(std::format("`{}` is changed", name), id);
    }
  }

  void read() {
    index_tree();
    for (auto id = 0; id < static_cast<int>(_tree.nodes_.size()); ++id) {
      auto const& each = at(id);
      if (each.kind_ == node_kind::string && names_a_version(each.text_)) {
        _into.used(each.text_, where(id));
      } else if (each.kind_ == node_kind::name && each.decl_ < 0 && parent(id) >= 0) {
        global(id);
      } else if (is_alias(id)) {
        library_name(id);
      }
    }
    // A tool of the library is one table for every loop: anywhere else it could be changed.
    for (auto const member : _own_tools) {
      if (!_followed.contains(member)) {
        lost("a tool of the library stands outside the list of a tool loop", member);
      }
    }
    // Nor may a function that is a thunk be called or handed on by the workflow itself.
    for (auto const decl : _thunk_locals) {
      if (std::ranges::any_of(_refs[decl], [&](int ref) { return !_followed.contains(ref); })) {
        lost("a function given to wf.parallel is also used in another way", _refs[decl].front());
      }
    }
    // A table followed by its local must stand nowhere else.
    for (auto const& each : _pending) {
      auto const& table = table_at(each.decl_);
      auto const  loose = std::ranges::any_of(table.others_, [&](int ref) { return !_followed.contains(ref); });
      auto const  grown = each.frozen_ && !table.writes_.empty();
      if (loose || grown) {
        _into.doubted("a table the check follows is also used in another way", each.where_, each.kinds_, each.tools_);
      }
    }
  }
};

// ---------------------------------------------------------------------------
// the manifest

struct manifest_of {
  std::string entry_;
};

auto surface_known(std::string_view surface) -> bool {
  if (surface == "lua-5.5") {
    return true;
  }
  constexpr auto prefix = std::string_view{"lua-5.5-v"};
  if (!surface.starts_with(prefix)) {
    return false;
  }
  auto const digits = surface.substr(prefix.size());
  auto       number = 0;
  auto const done   = std::from_chars(digits.data(), digits.data() + digits.size(), number);
  return done.ec == std::errc{} && done.ptr == digits.data() + digits.size() && number >= 1 && number <= newest_surface &&
         number != 14 && !digits.starts_with("0"); // no engine serves v14
}

// The members written in the outermost object of a valid JSON text, repeated keys counted each time.
auto members_written(std::string_view text) -> std::size_t {
  auto count  = std::size_t{0};
  auto depth  = 0;
  auto quoted = false;
  for (auto at = std::size_t{0}; at < text.size(); ++at) {
    auto const c = text[at];
    if (quoted) {
      at += c == '\\' ? 1U : 0U;
      quoted = c != '"';
    } else if (c == '"') {
      quoted = true;
    } else if (c == '{' || c == '[') {
      ++depth;
    } else if (c == '}' || c == ']') {
      --depth;
    } else if (c == ':' && depth == 1) {
      ++count;
    }
  }
  return count;
}

// Reads the manifest's part in the check; a form it does not know is an error, not an empty answer.
auto read_manifest(std::string_view text, reader& into) -> std::expected<manifest_of, std::string> {
  auto const broken   = [](std::string_view why) { return std::unexpected(std::format("bundle.json: {}", why)); };
  auto const document = json::document::parse(text);
  if (!document || !document->root().get_object()) {
    return std::unexpected("bundle.json is not a JSON object");
  }
  auto const root = document->root();
  // The reader keeps the last of two values; which one was meant cannot be told.
  if (members_written(text) != root.get_object()->size()) {
    return broken("a key is written twice");
  }
  auto const string_of = [&](std::string_view key) {
    return root.at_key(key).and_then([](json::value v) { return v.get<std::string_view>(); });
  };
  auto const where = std::string{"bundle.json"};
  auto const form  = root.at_key("schema_version").and_then([](json::value v) { return v.get<std::int64_t>(); });
  if (!form || (*form != 1 && *form != 2)) {
    return broken("schema_version is not 1 or 2, so it cannot be read");
  }
  into.used(std::format("manifest@{}", *form), where);
  auto const surface = string_of("engine_version");
  if (!surface || !surface_known(*surface)) {
    return broken("engine_version names no surface this program serves");
  }
  into.used(std::string{*surface}, where);
  auto const entry = string_of("entry");
  if (!entry || entry->empty() || entry->starts_with('/')) {
    return broken("entry names no file of the folder");
  }
  auto out = manifest_of{.entry_ = std::filesystem::path{*entry}.lexically_normal().generic_string()};
  if (out.entry_ == ".." || out.entry_.starts_with("../")) {
    return broken("entry names no file of the folder");
  }
  for (auto const key : {"needs", "grants"}) {
    auto const member = root.at_key(key);
    if (!member) {
      continue;
    }
    auto const entries = member->get_array();
    if (!entries) {
      return broken(std::format("{} is not a list", key));
    }
    for (auto const each : *entries) {
      auto const name = each.at_key("capability").and_then([](json::value v) { return v.get<std::string_view>(); });
      if (!name) {
        return broken(std::format("an entry of {} names no capability", key));
      }
      into.used(std::string{*name}, where);
    }
  }
  // A bundle's own steps: their files are not read yet, so what they call cannot be told.
  if (auto const member = root.at_key("activities")) {
    auto const steps = member->get_array();
    if (!steps) {
      return broken("activities is not a list");
    }
    for (auto const each : *steps) {
      if (auto const own = each.at_key("surface").and_then([](json::value v) { return v.get<std::string_view>(); })) {
        into.used(std::string{*own}, where);
      }
      into.doubted("activities names steps of the bundle's own, whose files the check does not read", where, {"capability"});
    }
  }
  if (auto const member = root.at_key("children")) {
    auto const children = member->get_array();
    if (!children) {
      return broken("children is not a list");
    }
    for (auto const each : *children) {
      auto const name = each.get<std::string_view>();
      if (!name) {
        return broken("an entry of children is not a name");
      }
      into.child(std::string{*name});
      if (name->contains('@')) {
        into.used(std::string{*name}, where);
        continue;
      }
      into.versionless(*name, "children", where);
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
  explicit source(std::string_view text) : _tokens(lua_syntax::tokens_of(text).value_or(std::vector<token>{})) {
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

namespace {

// A copy of the library, read once: many bundles of one database carry the same.
struct copy_says {
  std::string                                               why_;       // why it cannot be followed; else empty
  std::map<std::string, std::string, std::less<>>           constants_; // its `wf.NAME = "…"`
  std::map<std::string, std::set<std::string>, std::less<>> reaches_;   // what each of its functions names
};

auto copy_of(std::string_view text) -> copy_says const& {
  static auto read  = std::map<std::string, copy_says, std::less<>>{};
  auto        found = read.find(text);
  if (found != read.end()) {
    return found->second;
  }
  auto out = copy_says{};
  if (text.size() > largest_source || !lua_syntax::parse(text)) {
    out.why_ = "it is not Lua the check can read";
  } else {
    auto const code = source{text};
    out.constants_  = constants_of(code);
    out.reaches_    = library_reaches(text);
    // A tool named anywhere else is one the functions' constants do not tell of.
    for (auto i = std::size_t{0}; i < code.size(); ++i) {
      auto const constant = i >= 4 && code.is(i - 4, "wf") && code.is(i - 3, ".") && code.is(i - 1, "=");
      if (code.is_string(i) && !constant && names_a_version(code.text(i))) {
        out.why_ = "it names a tool in a form the check does not follow";
      }
    }
  }
  return read.emplace(std::string{text}, std::move(out)).first->second;
}

// How the list reads a bundle that runs with a copy of the library: this program's rules, with each tool replaced by the
// one the copy's constant of the same name holds. A function that names other than that is not followed.
struct copy_reading {
  change_list                                               list_;
  std::map<std::string, std::set<std::string>, std::less<>> unfollowed_; // and what each may call
};

auto with_copy(change_list const& list, copy_says const& copy, std::string_view current) -> copy_reading {
  auto const& now  = copy_of(current);
  auto        same = std::map<std::string, std::string, std::less<>>{}; // this program's tool to the copy's
  for (auto const& [name, tool] : now.constants_) {
    if (auto const theirs = copy.constants_.find(name); theirs != copy.constants_.end()) {
      same.emplace(tool, theirs->second);
    }
  }
  auto const of = [](auto const& table, std::string_view name) {
    auto const found = table.find(name);
    return found == table.end() ? std::set<std::string>{} : found->second;
  };
  auto out   = copy_reading{.list_ = list, .unfollowed_ = {}};
  auto names = std::set<std::string, std::less<>>{};
  for (auto const* table : {&now.reaches_, &copy.reaches_}) {
    for (auto const& [name, tools] : *table) {
      names.insert(name);
    }
  }
  for (auto const& name : names) {
    auto expected = std::set<std::string>{};
    auto missing  = false;
    for (auto const& tool : of(now.reaches_, name)) {
      auto const theirs = same.find(tool);
      missing           = missing || theirs == same.end();
      if (theirs != same.end()) {
        expected.insert(theirs->second);
      }
    }
    auto const actual = of(copy.reaches_, name);
    if (!copy.why_.empty() || missing || actual != expected) {
      auto may = actual;
      may.insert_range(of(now.reaches_, name));
      out.unfollowed_.emplace(name, std::move(may));
      out.list_.library_.erase(name);
    }
  }
  for (auto& [name, rules] : out.list_.library_) {
    if (is_constant(name)) {
      // A constant of the library is its own value in the copy.
      if (auto const theirs = copy.constants_.find(name); theirs != copy.constants_.end()) {
        for (auto& rule : rules) {
          rule.tool_ = theirs->second;
        }
      }
      continue;
    }
    for (auto& rule : rules) {
      if (auto const theirs = same.find(rule.tool_); theirs != same.end()) {
        rule.tool_ = theirs->second;
      }
    }
  }
  return out;
}

// Judged by a copy, a use of the library is no use of this program's: what changed in it does not reach the bundle. A rule
// for the children that a call needs listed still holds where the copy starts one of them.
void of_the_copy(reading& read, change_list const& list, copy_says const& copy, copy_reading const& table) {
  for (auto const& each : read.uses_) {
    // A constant has the copy's value, where the copy could be read.
    if (!each.tool_.starts_with("wf.") || (copy.why_.empty() && is_constant(std::string_view{each.tool_}.substr(3)))) {
      continue;
    }
    auto const name  = each.tool_.substr(3);
    auto const found = table.unfollowed_.find(name);
    if (!copy.why_.empty() || found != table.unfollowed_.end()) {
      auto const why = !copy.why_.empty() ? copy.why_ : std::format("what {} calls in it is not followed", each.tool_);
      read.doubts_.push_back({.why_   = std::format("it runs with its own copy of the library, and {}", why),
                              .where_ = each.where_,
                              .kinds_ = {"activity", "bundle", "capability"},
                              .tools_ = found == table.unfollowed_.end()
                                            ? std::vector<std::string>{}
                                            : std::vector<std::string>(found->second.begin(), found->second.end())});
    }
  }
  auto const needs_listed = [&](std::string_view tool) {
    if (!tool.starts_with("wf.")) {
      return false;
    }
    auto const reached = copy.reaches_.find(tool.substr(3));
    return reached != copy.reaches_.end() && std::ranges::any_of(list.entries_, [&](auto const& entry) {
             return entry.tool_ == tool && std::ranges::any_of(entry.unless_listed_, [&](std::string const& child) {
                      return reached->second.contains(child);
                    });
           });
  };
  std::erase_if(read.uses_, [&](use const& each) {
    return (each.tool_.starts_with("wf.") && !needs_listed(each.tool_)) || each.tool_ == library_module;
  });
}

} // namespace

auto read_uses(std::string_view manifest, std::span<lua_file const> files, change_list const& list, std::string_view library)
    -> std::expected<reading, std::string> {
  // The bundle's own copy of the library, where it has one that is not this program's.
  auto const own    = std::ranges::find(files, library_copy, &lua_file::path_);
  auto const copied = own != files.end() && !library.empty() && own->text_ != library;
  auto       table  = copied ? std::optional{with_copy(list, copy_of(own->text_), library)} : std::nullopt;
  auto       into   = reader{table ? table->list_ : list};
  auto       said   = read_manifest(manifest, into);
  if (!said) {
    return std::unexpected(std::move(said.error()));
  }
  // Every `.lua` file but the entry is a module named after its path.
  auto by_path = std::map<std::string, lua_file const*, std::less<>>{};
  auto modules = std::map<std::string, std::string, std::less<>>{};
  for (auto const& each : files) {
    by_path.emplace(each.path_, &each);
    if (each.path_ != said->entry_ && each.path_ != library_copy && each.path_.ends_with(".lua")) {
      auto name = each.path_.substr(0, each.path_.size() - 4);
      std::ranges::replace(name, '/', '.');
      modules.emplace(std::move(name), each.path_);
    }
  }
  if (!by_path.contains(said->entry_)) {
    return std::unexpected(std::format("the entry {} is not there", said->entry_));
  }
  auto next   = std::vector<std::string>{said->entry_};
  auto queued = std::set<std::string, std::less<>>{said->entry_};
  auto every  = false;
  for (auto at = std::size_t{0}; at < next.size(); ++at) {
    auto const  path = next[at];
    auto const& file = *by_path.at(path);
    if (file.text_.size() > largest_source) {
      return std::unexpected(std::format("{} is larger than 1 MiB, which the check does not read", path));
    }
    auto const tree = lua_syntax::parse(file.text_);
    if (!tree) {
      return std::unexpected(std::format("{} is not Lua the check can read: {}", path, tree.error()));
    }
    auto one = file_reader{into, *tree, path};
    one.read();
    for (auto const& [module, where] : one.modules_) {
      auto const found = modules.find(module);
      if (found == modules.end()) {
        return std::unexpected(std::format("{} requires {}, which is not in the folder", where, module));
      }
      if (queued.insert(found->second).second) {
        next.push_back(found->second);
      }
    }
    if (one.all_ && !every) {
      every = true;
      for (auto const& [name, module] : modules) {
        if (queued.insert(module).second) {
          next.push_back(module);
        }
      }
    }
  }
  auto out = into.take();
  if (table) {
    of_the_copy(out, list, copy_of(own->text_), *table);
  }
  return out;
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
