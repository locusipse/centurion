/// @file
/// @brief Lua's tokens and syntax tree, read from text and never run.
export module centurion.host.lua_syntax;

import std;

namespace centurion::host::lua_syntax {

/// What a token is. A keyword is a `name`.
export enum class token_kind { name, string, number, symbol };

/// One token.
export struct token {
  token_kind  kind_; ///< Its kind.
  std::string text_; ///< A string's value, else the source text.
  int         line_; ///< Its line, from 1.
};

/// The tokens of a Lua source, comments left out.
/// @param text The source.
/// @return The tokens, or what cannot be read, with its line.
export [[nodiscard]] auto tokens_of(std::string_view text) -> std::expected<std::vector<token>, std::string>;

/// What a node of the tree is; its children are given with each.
export enum class node_kind {
  nil,            ///< None.
  boolean,        ///< None.
  number,         ///< None; `text_` is the source.
  string,         ///< None; `text_` is the value.
  vararg,         ///< None.
  name,           ///< None; `decl_` is the local it names, or -1 for a global.
  index,          ///< Object, key. `flag_` for `.name`.
  call,           ///< Function or object, then the arguments. `flag_` for `object:name(...)`.
  function,       ///< Parameters (`decl`), then the body.
  table,          ///< Fields.
  field,          ///< Key and value when `flag_`, else the value.
  operation,      ///< Operands; `text_` is `#` for a length, else empty.
  paren,          ///< The expression.
  list,           ///< A list of names or expressions.
  decl,           ///< None; a local's name where it is declared.
  block,          ///< Statements.
  local,          ///< List of `decl`, list of values.
  assign,         ///< List of targets, list of values.
  call_statement, ///< The call.
  return_,        ///< The values.
  function_decl,  ///< Target, function.
  local_function, ///< `decl`, function.
  control         ///< A loop, a condition or a jump: its expressions, names and blocks.
};

/// One node.
export struct node {
  node_kind        kind_{};   ///< What it is.
  int              line_{};   ///< Its line, from 1.
  bool             flag_{};   ///< See `node_kind`.
  std::string      text_{};   ///< A name, a value or an operator.
  int              decl_{-1}; ///< Of a `name`: the node of its declaration.
  std::vector<int> kids_{};   ///< Its children, as indices into the tree.
};

/// A parsed source.
export struct tree {
  std::vector<node> nodes_;  ///< Every node.
  int               root_{}; ///< The chunk's block.
};

/// Parses a Lua 5.5 source. Expressions and blocks nest at most 200 deep, as in the language's own reader.
/// @param text The source.
/// @return The tree, or why it is not read, with its line.
export [[nodiscard]] auto parse(std::string_view text) -> std::expected<tree, std::string>;

} // namespace centurion::host::lua_syntax
