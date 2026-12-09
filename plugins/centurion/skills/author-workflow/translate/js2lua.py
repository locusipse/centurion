#!/usr/bin/env python3
"""Translate a Claude Code dynamic workflow script into a Centurion bundle (ADR-0090).

    js2lua.py SCRIPT.js --out DIR --repository ABSOLUTE_PATH [--name NAME] [--version N] [--json]

The script is JavaScript in the form Claude Code's workflow runner reads: `export const meta`, a body that calls
`agent()`, `parallel()`, `phase()`, `log()` and reads `args`. The output is a bundle directory (bundle.json and
main.lua) that requires `centurion.workflow` (ADR-0088) and needs `centurion-agent-call@1` installed beside it.

Nothing is dropped silently. Every construct the translator does not handle is recorded with its line, and when there
is any, no bundle is written: the exit status is 2 and the report names each construct. A file that is not readable
JavaScript exits 1. Exit 0 means a bundle was written.

Standard library only (ADR-0090 section 1): the tokenizer and the recursive-descent parser below read the subset of
JavaScript that workflow scripts use.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

# --- Errors -------------------------------------------------------------------------------------------------------------


class ParseError(Exception):
    def __init__(self, message: str, line: int):
        super().__init__(message)
        self.line = line


# --- Names --------------------------------------------------------------------------------------------------------------

LUA_KEYWORDS = {
    "and", "break", "do", "else", "elseif", "end", "false", "for", "function", "goto", "if", "in", "local", "nil",
    "not", "or", "repeat", "return", "then", "true", "until", "while",
}
# Names a bundle already uses or that the translator's prelude defines: a script's identifier with one of these gets a
# `u_` prefix, so it cannot shadow them.
LUA_RESERVED = LUA_KEYWORDS | {
    "wf", "json", "workflow", "args", "string", "table", "math", "type", "tostring", "tonumber", "select", "pairs",
    "ipairs", "pcall", "error", "require", "print", "utf8", "setmetatable", "getmetatable",
}
PARALLEL_CALLS = {"agent", "parallel", "phase", "log"}
KNOWN_GLOBALS = {"JSON", "Promise", "Math", "Object", "Array", "String", "Number", "Boolean", "Error", "console",
                 "pipeline", "schema", "schemas", "process", "require"}
AGENT_OPTION_KEYS = {"model", "effort", "tools", "system", "schema", "max_budget_usd", "deadline_ms", "label", "phase"}
# The library's defaults (ADR-0088): a call that names none of these uses them, so the grant must allow them.
DEFAULT_MODEL = "haiku"
DEFAULT_EFFORT = "low"
DEFAULT_BUDGET_USD = 1
DEFAULT_DEADLINE_MS = 600000
DEFAULT_TOOLS = ("Read", "Grep", "Glob")
IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")


def lua_name(js: str) -> str:
    name = js.replace("$", "_S")
    if name in LUA_RESERVED or name.startswith("js_") or name.startswith("u_"):
        name = "u_" + name
    return name


def lua_quote(text: str) -> str:
    out = ['"']
    for ch in text:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        elif ord(ch) < 32 or ord(ch) == 127:
            out.append("\\%d" % ord(ch))
        else:
            out.append(ch)
    out.append('"')
    return "".join(out)


# --- Tokenizer ----------------------------------------------------------------------------------------------------------

PUNCTUATORS = sorted(
    ["{", "}", "(", ")", "[", "]", ";", ",", "<=", ">=", "===", "!==", "==", "!=", "<", ">", "+", "-", "*", "/", "%",
     "++", "--", "+=", "-=", "*=", "/=", "%=", "&&=", "||=", "??=", "**=", "&&", "||", "??", "?.", "&", "|", "^", "!",
     "~", "?", ":", "=>", "=", ".", "...", "**", "<<", ">>>", ">>", "<<=", ">>=", ">>>=", "&=", "|=", "^=", "&=" ],
    key=len, reverse=True)
PUNCTUATORS = list(dict.fromkeys(PUNCTUATORS))
ID_RE = re.compile(r"[A-Za-z_$][A-Za-z0-9_$]*")
NUM_RE = re.compile(r"0[xX][0-9a-fA-F_]+|(?:\d[\d_]*\.?[\d_]*|\.\d[\d_]*)(?:[eE][+-]?\d+)?")
ESCAPES = {"n": "\n", "t": "\t", "r": "\r", "b": "\b", "f": "\f", "v": "\v", "0": "\0"}
REGEX_AFTER_IDS = {"return", "typeof", "case", "do", "else", "in", "of", "new", "delete", "void", "throw", "await",
                   "yield"}


class Tok:
    __slots__ = ("kind", "value", "line", "nl")

    def __init__(self, kind, value, line, nl):
        self.kind = kind
        self.value = value
        self.line = line
        self.nl = nl  # a line break comes before this token


def read_escape(src: str, j: int):
    ch = src[j]
    if ch == "x":
        return chr(int(src[j + 1:j + 3], 16)), j + 3
    if ch == "u":
        if src[j + 1] == "{":
            end = src.index("}", j)
            return chr(int(src[j + 2:end], 16)), end + 1
        return chr(int(src[j + 1:j + 5], 16)), j + 5
    if ch == "\n":
        return "", j + 1
    return ESCAPES.get(ch, ch), j + 1


def skip_template_expression(src: str, j: int, line: int) -> int:
    depth = 1
    while j < len(src):
        ch = src[j]
        if ch in "'\"`":
            quote = ch
            j += 1
            while j < len(src) and src[j] != quote:
                j += 2 if src[j] == "\\" else 1
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return j
        j += 1
    raise ParseError("unterminated template expression", line)


def regex_allowed(toks):
    if not toks:
        return True
    last = toks[-1]
    if last.kind in ("num", "str", "tmpl", "regex"):
        return False
    if last.kind == "id":
        return last.value in REGEX_AFTER_IDS
    return last.value not in (")", "]", "}")


def tokenize(src: str, line: int = 1):
    toks = []
    i = 0
    n = len(src)
    nl = False
    while True:
        while i < n:
            ch = src[i]
            if ch == "\n":
                line += 1
                nl = True
                i += 1
            elif ch in " \t\r﻿":
                i += 1
            elif src.startswith("//", i):
                end = src.find("\n", i)
                i = n if end < 0 else end
            elif src.startswith("/*", i):
                end = src.find("*/", i + 2)
                if end < 0:
                    raise ParseError("unterminated comment", line)
                chunk = src[i:end]
                line += chunk.count("\n")
                nl = nl or "\n" in chunk
                i = end + 2
            else:
                break
        if i >= n:
            toks.append(Tok("eof", None, line, True))
            return toks
        ch = src[i]
        start = line
        if ch.isalpha() or ch in "_$":
            m = ID_RE.match(src, i)
            toks.append(Tok("id", m.group(), start, nl))
            i = m.end()
        elif ch.isdigit() or (ch == "." and i + 1 < n and src[i + 1].isdigit()):
            m = NUM_RE.match(src, i)
            toks.append(Tok("num", m.group(), start, nl))
            i = m.end()
        elif ch in "'\"":
            j = i + 1
            buf = []
            while True:
                if j >= n or src[j] == "\n":
                    raise ParseError("unterminated string", start)
                if src[j] == ch:
                    j += 1
                    break
                if src[j] == "\\":
                    text, j = read_escape(src, j + 1)
                    buf.append(text)
                else:
                    buf.append(src[j])
                    j += 1
            toks.append(Tok("str", "".join(buf), start, nl))
            i = j
        elif ch == "`":
            j = i + 1
            parts = []
            buf = []
            while True:
                if j >= n:
                    raise ParseError("unterminated template", start)
                if src[j] == "`":
                    j += 1
                    break
                if src[j] == "\\":
                    text, j = read_escape(src, j + 1)
                    buf.append(text)
                elif src.startswith("${", j):
                    if buf:
                        parts.append(("s", "".join(buf)))
                        buf = []
                    end = skip_template_expression(src, j + 2, line)
                    parts.append(("e", src[j + 2:end], line + src.count("\n", i, j)))
                    j = end + 1
                else:
                    buf.append(src[j])
                    j += 1
            if buf:
                parts.append(("s", "".join(buf)))
            line += src.count("\n", i, j)
            toks.append(Tok("tmpl", parts, start, nl))
            i = j
        elif ch == "/" and regex_allowed(toks):
            j = i + 1
            in_class = False
            while True:
                if j >= n or src[j] == "\n":
                    raise ParseError("unterminated regular expression", start)
                c2 = src[j]
                if c2 == "\\":
                    j += 2
                    continue
                if c2 == "[":
                    in_class = True
                elif c2 == "]":
                    in_class = False
                elif c2 == "/" and not in_class:
                    j += 1
                    break
                j += 1
            while j < n and src[j].isalnum():
                j += 1
            toks.append(Tok("regex", src[i:j], start, nl))
            i = j
        else:
            for punct in PUNCTUATORS:
                if src.startswith(punct, i):
                    break
            else:
                raise ParseError("unexpected character " + repr(ch), start)
            toks.append(Tok("punc", punct, start, nl))
            i += len(punct)
        nl = False


# --- Parser -------------------------------------------------------------------------------------------------------------

ASSIGN_OPS = {"=", "+=", "-=", "*=", "/=", "%=", "||=", "&&=", "??=", "**=", "<<=", ">>=", ">>>=", "&=", "|=", "^="}
BINARY_PREC = {"??": 1, "||": 2, "&&": 3, "|": 4, "^": 5, "&": 6, "===": 7, "!==": 7, "==": 7, "!=": 7, "<": 8,
               ">": 8, "<=": 8, ">=": 8, "in": 8, "instanceof": 8, "<<": 9, ">>": 9, ">>>": 9, "+": 10, "-": 10,
               "*": 11, "/": 11, "%": 11, "**": 12}
UNSUPPORTED_BINARY = {"|", "^", "&", "<<", ">>", ">>>", "**", "in", "instanceof", "==", "!="}
OPEN = ("(", "[", "{")
CLOSE = (")", "]", "}")


class Parser:
    """Recursive descent over the tokens. Constructs outside the translated subset are recorded in `problems` and
    parsed where their shape is clear, so the report names every one of them in the script."""

    def __init__(self, toks, problems):
        self.toks = toks
        self.i = 0
        self.problems = problems

    # token access
    def peek(self, k=0):
        return self.toks[min(self.i + k, len(self.toks) - 1)]

    def next(self):
        tok = self.toks[self.i]
        if tok.kind != "eof":
            self.i += 1
        return tok

    def at(self, value, k=0):
        tok = self.peek(k)
        return tok.kind in ("punc", "id") and tok.value == value

    def eat(self, value):
        if self.at(value):
            return self.next()
        return None

    def fail(self, message):
        tok = self.peek()
        found = "end of file" if tok.kind == "eof" else repr(tok.value)
        raise ParseError(f"{message}, found {found}", tok.line)

    def expect(self, value):
        if not self.at(value):
            self.fail(f"expected {value!r}")
        return self.next()

    def problem(self, construct, line):
        self.problems.append((construct, line))

    def semi(self):
        if self.eat(";"):
            return
        tok = self.peek()
        if tok.kind == "eof" or tok.nl or self.at("}"):
            return
        self.fail("expected ';'")

    def skip_group(self):
        opener = self.next()
        if opener.kind != "punc" or opener.value not in OPEN:
            self.fail("expected a bracket")
        depth = 1
        while depth:
            tok = self.next()
            if tok.kind == "eof":
                raise ParseError("unbalanced brackets", opener.line)
            if tok.kind == "punc" and tok.value in OPEN:
                depth += 1
            elif tok.kind == "punc" and tok.value in CLOSE:
                depth -= 1

    # statements
    def program(self):
        body = []
        while self.peek().kind != "eof":
            body.append(self.statement())
        return body

    def block(self):
        self.expect("{")
        body = []
        while not self.at("}"):
            if self.peek().kind == "eof":
                self.fail("expected '}'")
            body.append(self.statement())
        self.expect("}")
        return body

    def statement(self):
        tok = self.peek()
        line = tok.line
        if tok.kind == "punc":
            if tok.value == "{":
                return {"k": "block", "body": self.block(), "line": line}
            if tok.value == ";":
                self.next()
                return {"k": "empty", "line": line}
        if tok.kind == "id":
            value = tok.value
            if value == "export":
                self.next()
                node = self.statement()
                node["export"] = True
                return node
            if value in ("const", "let", "var"):
                node = self.var_decl()
                self.semi()
                return node
            if value == "async" and self.at("function", 1):
                self.next()
                return self.function_decl()
            if value == "function":
                return self.function_decl()
            if value == "return":
                self.next()
                expr = None
                nxt = self.peek()
                if not (nxt.kind == "eof" or nxt.nl or self.at(";") or self.at("}")):
                    expr = self.expression()
                self.semi()
                return {"k": "return", "expr": expr, "line": line}
            if value == "if":
                self.next()
                self.expect("(")
                test = self.expression()
                self.expect(")")
                cons = self.statement()
                alt = self.statement() if self.eat("else") else None
                return {"k": "if", "test": test, "cons": cons, "alt": alt, "line": line}
            if value == "for":
                return self.for_statement()
            if value == "while":
                self.next()
                self.expect("(")
                test = self.expression()
                self.expect(")")
                return {"k": "while", "test": test, "body": self.statement(), "line": line}
            if value == "do":
                self.next()
                self.problem("do_while", line)
                self.statement()
                self.expect("while")
                self.skip_group()
                self.semi()
                return {"k": "unsupported", "line": line}
            if value == "try":
                return self.try_statement()
            if value == "throw":
                self.next()
                expr = self.expression()
                self.semi()
                return {"k": "throw", "expr": expr, "line": line}
            if value in ("break", "continue"):
                self.next()
                if self.peek().kind == "id" and not self.peek().nl:
                    self.problem("labeled_" + value, line)
                    self.next()
                self.semi()
                return {"k": value, "line": line}
            if value == "switch":
                self.next()
                self.problem("switch", line)
                self.skip_group()
                self.skip_group()
                return {"k": "unsupported", "line": line}
            if value == "class":
                self.next()
                self.problem("class_declaration", line)
                while not self.at("{"):
                    self.next()
                self.skip_group()
                return {"k": "unsupported", "line": line}
        expr = self.expression()
        self.semi()
        return {"k": "expr", "expr": expr, "line": line}

    def var_decl(self):
        line = self.peek().line
        kind = self.next().value
        decls = []
        while True:
            pattern = self.binding()
            init = self.assignment() if self.eat("=") else None
            decls.append((pattern, init))
            if not self.eat(","):
                break
        return {"k": "var", "kind": kind, "decls": decls, "line": line}

    def binding(self):
        tok = self.peek()
        if tok.kind == "id":
            self.next()
            return ("id", tok.value)
        if self.at("{"):
            self.next()
            entries = []
            bad = False
            while not self.at("}"):
                if self.at("..."):
                    self.next()
                    self.problem("rest_pattern", tok.line)
                    bad = True
                key_tok = self.next()
                if key_tok.kind not in ("id", "str"):
                    raise ParseError("expected a property name", key_tok.line)
                if self.eat(":"):
                    sub = self.binding()
                    if sub[0] == "id":
                        entries.append((key_tok.value, sub[1]))
                    else:
                        self.problem("nested_destructuring", tok.line)
                        bad = True
                elif self.eat("="):
                    self.problem("destructuring_default", tok.line)
                    self.assignment()
                    bad = True
                else:
                    entries.append((key_tok.value, key_tok.value))
                if not self.eat(","):
                    break
            self.expect("}")
            return ("bad",) if bad else ("obj", entries)
        if self.at("["):
            self.skip_group()
            self.problem("array_destructuring", tok.line)
            return ("bad",)
        self.fail("expected a name")

    def params(self):
        self.expect("(")
        names = []
        while not self.at(")"):
            if self.at("..."):
                tok = self.next()
                self.problem("rest_parameter", tok.line)
                self.binding()
                names.append(("bad",))
            else:
                pattern = self.binding()
                if self.at("="):
                    self.problem("default_parameter", self.peek().line)
                    self.next()
                    self.assignment()
                    pattern = ("bad",)
                names.append(pattern)
            if not self.eat(","):
                break
        self.expect(")")
        return names

    def function_decl(self):
        line = self.expect("function").line
        if self.eat("*"):
            self.problem("generator", line)
        name = self.next().value
        params = self.params()
        body = self.block()
        return {"k": "fundecl", "name": name, "params": params, "body": body, "line": line}

    def for_statement(self):
        line = self.expect("for").line
        if self.at("await"):
            self.problem("for_await", line)
            self.next()
        self.expect("(")
        if self.peek().kind == "id" and self.peek().value in ("const", "let", "var") and self.at("of", 2):
            self.next()
            pattern = self.binding()
            self.expect("of")
            iterable = self.assignment()
            self.expect(")")
            return {"k": "forof", "pattern": pattern, "iter": iterable, "body": self.statement(), "line": line}
        if self.peek().kind == "id" and self.peek().value in ("const", "let", "var") and self.at("in", 2):
            self.problem("for_in", line)
            self.skip_group_until_close_paren()
            return {"k": "unsupported", "line": line}
        init = None
        if self.at(";"):
            pass
        elif self.peek().kind == "id" and self.peek().value in ("const", "let", "var"):
            init = self.var_decl()
        else:
            init = {"k": "expr", "expr": self.expression(), "line": line}
        self.expect(";")
        test = None if self.at(";") else self.expression()
        self.expect(";")
        update = None if self.at(")") else self.expression()
        self.expect(")")
        return {"k": "for", "init": init, "test": test, "update": update, "body": self.statement(), "line": line}

    def skip_group_until_close_paren(self):
        depth = 1
        while depth:
            tok = self.next()
            if tok.kind == "eof":
                raise ParseError("unbalanced parentheses", tok.line)
            if tok.kind == "punc" and tok.value == "(":
                depth += 1
            elif tok.kind == "punc" and tok.value == ")":
                depth -= 1

    def try_statement(self):
        line = self.expect("try").line
        self.block()
        construct = "try_catch"
        if self.eat("catch"):
            if self.eat("("):
                self.binding()
                self.expect(")")
            self.block()
        if self.eat("finally"):
            construct = "try_finally" if construct == "try_finally" else "try_catch"
            self.block()
        self.problem(construct, line)
        return {"k": "unsupported", "line": line}

    # expressions
    def expression(self):
        return self.assignment()

    def is_arrow_ahead(self):
        tok = self.peek()
        if tok.kind == "id" and self.at("=>", 1):
            return True
        if tok.kind == "id" and tok.value == "async" and self.peek(1).kind == "id" and self.at("=>", 2):
            return True
        offset = 0
        if tok.kind == "id" and tok.value == "async" and self.at("(", 1):
            offset = 1
        if not self.at("(", offset):
            return False
        depth = 0
        k = self.i + offset
        while True:
            t = self.toks[k]
            if t.kind == "eof":
                return False
            if t.kind == "punc" and t.value in OPEN:
                depth += 1
            elif t.kind == "punc" and t.value in CLOSE:
                depth -= 1
                if depth == 0:
                    break
            k += 1
        after = self.toks[k + 1]
        return after.kind == "punc" and after.value == "=>"

    def arrow(self):
        line = self.peek().line
        if self.at("async") and not self.at("=>", 1):
            self.next()
        if self.at("("):
            params = self.params()
        else:
            params = [("id", self.next().value)]
        self.expect("=>")
        if self.at("{"):
            return {"k": "arrow", "params": params, "kind": "block", "body": self.block(), "line": line}
        return {"k": "arrow", "params": params, "kind": "expr", "body": self.assignment(), "line": line}

    def assignment(self):
        if self.is_arrow_ahead():
            return self.arrow()
        left = self.conditional()
        tok = self.peek()
        if tok.kind == "punc" and tok.value in ASSIGN_OPS:
            self.next()
            value = self.assignment()
            if tok.value not in ("=", "+=", "-=", "*=", "/=", "%="):
                self.problem("operator " + tok.value, tok.line)
            return {"k": "assign", "op": tok.value, "target": left, "value": value, "line": tok.line}
        return left

    def conditional(self):
        test = self.binary(1)
        if self.at("?"):
            line = self.next().line
            cons = self.assignment()
            self.expect(":")
            alt = self.assignment()
            return {"k": "cond", "test": test, "a": cons, "b": alt, "line": line}
        return test

    def binary(self, minprec):
        left = self.unary()
        while True:
            tok = self.peek()
            if tok.kind == "punc" or (tok.kind == "id" and tok.value in ("in", "instanceof")):
                op = tok.value
            else:
                return left
            prec = BINARY_PREC.get(op)
            if prec is None or prec < minprec:
                return left
            self.next()
            if op in UNSUPPORTED_BINARY:
                self.problem("operator " + op, tok.line)
            right = self.binary(prec + 1)
            left = {"k": "bin", "op": op, "l": left, "r": right, "line": tok.line}

    def unary(self):
        tok = self.peek()
        if tok.kind == "punc" and tok.value in ("!", "-", "+", "~"):
            self.next()
            if tok.value in ("+", "~"):
                self.problem("operator " + tok.value, tok.line)
            return {"k": "unary", "op": tok.value, "e": self.unary(), "line": tok.line}
        if tok.kind == "punc" and tok.value in ("++", "--"):
            self.next()
            return {"k": "update", "op": tok.value, "target": self.unary(), "prefix": True, "line": tok.line}
        if tok.kind == "id" and tok.value == "typeof":
            self.next()
            return {"k": "typeof", "e": self.unary(), "line": tok.line}
        if tok.kind == "id" and tok.value in ("void", "delete"):
            self.next()
            self.problem(tok.value, tok.line)
            self.unary()
            return {"k": "unsupported", "line": tok.line}
        if tok.kind == "id" and tok.value == "await":
            self.next()
            return {"k": "await", "e": self.unary(), "line": tok.line}
        if tok.kind == "id" and tok.value == "new":
            self.next()
            callee = self.primary()
            while self.at("."):
                dot = self.next()
                callee = {"k": "member", "obj": callee, "name": self.next().value, "line": dot.line}
            args = self.args() if self.at("(") else []
            return self.postfix({"k": "new", "callee": callee, "args": args, "line": tok.line})
        return self.postfix()

    def postfix(self, start=None):
        expr = start if start is not None else self.primary()
        while True:
            tok = self.peek()
            if tok.kind == "punc" and tok.value == "(":
                expr = {"k": "call", "callee": expr, "args": self.args(), "line": tok.line}
            elif tok.kind == "punc" and tok.value in (".", "?."):
                self.next()
                if tok.value == "?.":
                    self.problem("optional_chaining", tok.line)
                name = self.next()
                if name.kind != "id":
                    raise ParseError("expected a property name", name.line)
                expr = {"k": "member", "obj": expr, "name": name.value, "line": tok.line}
            elif tok.kind == "punc" and tok.value == "[":
                self.next()
                index = self.expression()
                self.expect("]")
                expr = {"k": "index", "obj": expr, "idx": index, "line": tok.line}
            elif tok.kind == "punc" and tok.value in ("++", "--") and not tok.nl:
                self.next()
                expr = {"k": "update", "op": tok.value, "target": expr, "prefix": False, "line": tok.line}
            elif tok.kind == "tmpl":
                self.problem("tagged_template", tok.line)
                self.next()
                expr = {"k": "unsupported", "line": tok.line}
            else:
                return expr

    def args(self):
        self.expect("(")
        out = []
        while not self.at(")"):
            if self.at("..."):
                tok = self.next()
                self.problem("spread_argument", tok.line)
            out.append(self.assignment())
            if not self.eat(","):
                break
        self.expect(")")
        return out

    def function_expr(self):
        line = self.peek().line
        if self.at("async"):
            self.next()
        self.expect("function")
        if self.eat("*"):
            self.problem("generator", line)
        if self.peek().kind == "id":
            self.next()
        params = self.params()
        body = self.block()
        return {"k": "fnexpr", "params": params, "body": body, "line": line}

    def primary(self):
        tok = self.peek()
        if tok.kind == "num":
            self.next()
            return {"k": "num", "text": tok.value, "line": tok.line}
        if tok.kind == "str":
            self.next()
            return {"k": "str", "value": tok.value, "line": tok.line}
        if tok.kind == "tmpl":
            self.next()
            parts = []
            for part in tok.value:
                if part[0] == "s":
                    parts.append(("s", part[1]))
                else:
                    sub = Parser(tokenize(part[1], part[2]), self.problems)
                    expr = sub.expression()
                    if sub.peek().kind != "eof":
                        sub.fail("unexpected text in template")
                    parts.append(("e", expr))
            return {"k": "tmpl", "parts": parts, "line": tok.line}
        if tok.kind == "regex":
            self.next()
            self.problem("regex_literal", tok.line)
            return {"k": "unsupported", "line": tok.line}
        if tok.kind == "id":
            value = tok.value
            if value in ("true", "false"):
                self.next()
                return {"k": "bool", "value": value == "true", "line": tok.line}
            if value in ("null", "undefined"):
                self.next()
                return {"k": "null", "line": tok.line}
            if value == "this":
                self.next()
                self.problem("this", tok.line)
                return {"k": "unsupported", "line": tok.line}
            if value == "class":
                self.next()
                self.problem("class_expression", tok.line)
                while not self.at("{"):
                    self.next()
                self.skip_group()
                return {"k": "unsupported", "line": tok.line}
            if value == "function" or (value == "async" and self.at("function", 1)):
                return self.function_expr()
            self.next()
            return {"k": "id", "name": value, "line": tok.line}
        if tok.kind == "punc":
            if tok.value == "(":
                self.next()
                expr = self.expression()
                self.expect(")")
                return expr
            if tok.value == "[":
                return self.array_literal()
            if tok.value == "{":
                return self.object_literal()
        self.fail("expected an expression")

    def array_literal(self):
        line = self.expect("[").line
        items = []
        while not self.at("]"):
            if self.at(","):
                self.problem("array_hole", self.peek().line)
                self.next()
                continue
            if self.at("..."):
                tok = self.next()
                self.problem("array_spread", tok.line)
            items.append(self.assignment())
            if not self.eat(","):
                break
        self.expect("]")
        return {"k": "array", "items": items, "line": line}

    def object_literal(self):
        line = self.expect("{").line
        props = []
        while not self.at("}"):
            tok = self.peek()
            if self.at("..."):
                self.next()
                props.append(("spread", self.assignment()))
            elif self.at("["):
                self.next()
                self.expression()
                self.expect("]")
                self.problem("computed_key", tok.line)
                if self.eat(":"):
                    self.assignment()
                props.append(("bad",))
            else:
                key_tok = self.next()
                if key_tok.kind not in ("id", "str", "num"):
                    raise ParseError("expected a property name", key_tok.line)
                key = key_tok.value
                if self.at("("):
                    self.problem("object_method", key_tok.line)
                    self.params()
                    self.block()
                    props.append(("bad",))
                elif self.eat(":"):
                    props.append(("prop", key, self.assignment(), key_tok.line))
                elif key_tok.kind == "id" and (self.at(",") or self.at("}")):
                    props.append(("prop", key, {"k": "id", "name": key, "line": key_tok.line}, key_tok.line))
                else:
                    self.problem("object_shorthand", key_tok.line)
                    props.append(("bad",))
            if not self.eat(","):
                break
        self.expect("}")
        return {"k": "object", "props": props, "line": line}


def parse(src: str, problems):
    toks = tokenize(src)
    return Parser(toks, problems).program()


# --- Translator ---------------------------------------------------------------------------------------------------------

# Prelude helpers, each with the helpers it calls. A helper is emitted only when the script uses it.
HELPERS = {
    "js_lengths": ([], "local js_lengths = {}"),
    "js_sized": (["js_lengths"], "local function js_sized(t, n)\n  js_lengths[t] = n\n  return t\nend"),
    "js_len": (["js_lengths"], "local function js_len(v)\n  if type(v) == \"string\" then return #v end\n"
                               "  return js_lengths[v] or #v\nend"),
    "js_str": ([], "local function js_str(v)\n  if v == nil then return \"null\" end\n"
                   "  local t = type(v)\n  if t == \"string\" then return v end\n"
                   "  if t == \"boolean\" then return tostring(v) end\n"
                   "  if t == \"number\" then\n    if math.type(v) == \"float\" and v == math.floor(v) then\n"
                   "      return string.format(\"%d\", v)\n    end\n    return tostring(v)\n  end\n"
                   "  return json.encode(v)\nend"),
    "js_truthy": ([], "local function js_truthy(v)\n  return v ~= nil and v ~= false and v ~= 0 and v ~= \"\"\nend"),
    "js_add": (["js_str"], "local function js_add(a, b)\n  if type(a) == \"string\" or type(b) == \"string\" then\n"
                           "    return js_str(a) .. js_str(b)\n  end\n  return a + b\nend"),
    "js_map": (["js_len", "js_sized"], "local function js_map(list, f)\n  local n = js_len(list)\n"
                                       "  local out = {}\n  for i = 1, n do out[i] = f(list[i], i - 1) end\n"
                                       "  return js_sized(out, n)\nend"),
    "js_filter": (["js_len", "js_sized", "js_truthy"], "local function js_filter(list, f)\n  local out = {}\n"
                                                      "  local n = 0\n  for i = 1, js_len(list) do\n"
                                                      "    local v = list[i]\n"
                                                      "    if js_truthy(f(v, i - 1)) then\n"
                                                      "      n = n + 1\n      out[n] = v\n    end\n  end\n"
                                                      "  return js_sized(out, n)\nend"),
    "js_find": (["js_len", "js_truthy"], "local function js_find(list, f)\n  for i = 1, js_len(list) do\n"
                                         "    local v = list[i]\n    if js_truthy(f(v, i - 1)) then return v end\n"
                                         "  end\n  return nil\nend"),
    "js_some": (["js_len", "js_truthy"], "local function js_some(list, f)\n  for i = 1, js_len(list) do\n"
                                         "    if js_truthy(f(list[i], i - 1)) then return true end\n  end\n"
                                         "  return false\nend"),
    "js_every": (["js_len", "js_truthy"], "local function js_every(list, f)\n  for i = 1, js_len(list) do\n"
                                          "    if not js_truthy(f(list[i], i - 1)) then return false end\n  end\n"
                                          "  return true\nend"),
    "js_forEach": (["js_len"], "local function js_forEach(list, f)\n  for i = 1, js_len(list) do\n"
                               "    f(list[i], i - 1)\n  end\nend"),
    "js_join": (["js_len", "js_str"], "local function js_join(list, sep)\n  local parts = {}\n"
                                      "  for i = 1, js_len(list) do\n"
                                      "    local v = list[i]\n    parts[i] = v == nil and \"\" or js_str(v)\n  end\n"
                                      "  return table.concat(parts, sep or \",\")\nend"),
    "js_concat": (["js_len", "js_sized"], "local function js_concat(list, other)\n  local out = {}\n"
                                          "  local n = 0\n  for i = 1, js_len(list) do\n"
                                          "    n = n + 1\n    out[n] = list[i]\n  end\n"
                                          "  if type(other) == \"table\" then\n"
                                          "    for i = 1, js_len(other) do\n      n = n + 1\n"
                                          "      out[n] = other[i]\n    end\n  else\n    n = n + 1\n"
                                          "    out[n] = other\n  end\n  return js_sized(out, n)\nend"),
    "js_includes": (["js_len", "js_str"], "local function js_includes(list, v)\n"
                                          "  if type(list) == \"string\" then\n"
                                          "    return string.find(list, js_str(v), 1, true) ~= nil\n  end\n"
                                          "  for i = 1, js_len(list) do\n"
                                          "    if list[i] == v then return true end\n  end\n  return false\nend"),
    "js_push": (["js_len", "js_lengths"], "local function js_push(list, v)\n  local n = js_len(list) + 1\n"
                                          "  list[n] = v\n  if js_lengths[list] then js_lengths[list] = n end\n"
                                          "  return n\nend"),
    "js_slice": (["js_len", "js_sized"], "local function js_slice(list, a, b)\n  local n = js_len(list)\n"
                                         "  local s = a or 0\n  local e = b or n\n"
                                         "  if s < 0 then s = math.max(n + s, 0) end\n"
                                         "  if e < 0 then e = math.max(n + e, 0) end\n"
                                         "  local out = {}\n  local m = 0\n"
                                         "  for i = s + 1, math.min(e, n) do\n    m = m + 1\n    out[m] = list[i]\n"
                                         "  end\n  return js_sized(out, m)\nend"),
    "js_trim": ([], "local function js_trim(s)\n"
                    "  return (string.gsub(string.gsub(s, \"^%s+\", \"\"), \"%s+$\", \"\"))\nend"),
    "js_split": ([], "local function js_split(s, sep)\n  if sep == nil then return { s } end\n"
                     "  local out = {}\n  if sep == \"\" then\n"
                     "    for ch in string.gmatch(s, \".\") do out[#out + 1] = ch end\n    return out\n  end\n"
                     "  local start = 1\n  while true do\n"
                     "    local i, j = string.find(s, sep, start, true)\n"
                     "    if not i then\n      out[#out + 1] = string.sub(s, start)\n      return out\n    end\n"
                     "    out[#out + 1] = string.sub(s, start, i - 1)\n    start = j + 1\n  end\nend"),
    "js_startsWith": ([], "local function js_startsWith(s, p)\n  return string.sub(s, 1, #p) == p\nend"),
    "js_endsWith": ([], "local function js_endsWith(s, p)\n  return p == \"\" or string.sub(s, -#p) == p\nend"),
    "js_then": ([], "local function js_then(v, f)\n  return f(v)\nend"),
    "js_pick": ([], "local function js_pick(c, a, b)\n  if c then return a() end\n  return b()\nend"),
    "js_and": (["js_truthy"], "local function js_and(a, f)\n  if js_truthy(a) then return f() end\n  return a\nend"),
    "js_or": (["js_truthy"], "local function js_or(a, f)\n  if js_truthy(a) then return a end\n  return f()\nend"),
    "js_coalesce": ([], "local function js_coalesce(a, f)\n  if a == nil then return f() end\n  return a\nend"),
    "js_get": ([], "local function js_get(obj, key)\n  if type(key) == \"number\" then return obj[key + 1] end\n"
                   "  return obj[key]\nend"),
    "js_set": ([], "local function js_set(obj, key, v)\n  if type(key) == \"number\" then\n"
                   "    obj[key + 1] = v\n  else\n    obj[key] = v\n  end\nend"),
    "js_extend": ([], "local function js_extend(target, ...)\n  for i = 1, select(\"#\", ...) do\n"
                      "    local src = select(i, ...)\n    if type(src) == \"table\" then\n"
                      "      for k, v in pairs(src) do target[k] = v end\n    end\n  end\n  return target\nend"),
    "js_typeof": ([], "local function js_typeof(v)\n  if v == nil then return \"undefined\" end\n"
                      "  if type(v) == \"table\" then return \"object\" end\n  return type(v)\nend"),
    "js_error": (["js_str"], "local function js_error(message)\n  return js_str(message)\nend"),
    "js_parallel": (["js_len", "js_sized"], "local function js_parallel(thunks, opts)\n  local posts = {}\n  local wrapped = {}\n"
                                "  for i = 1, js_len(thunks) do\n    wrapped[i] = function()\n"
                                "      local prompt, options, post = thunks[i]()\n"
                                "      posts[i] = post or false\n      return prompt, options\n    end\n  end\n"
                                "  local library = wf.parallel(wrapped, opts)\n"
                                "  local results = {}\n"
                                "  for i = 1, library.n do\n"
                                "    results[i] = library[i]\n"
                                "    if posts[i] then results[i] = posts[i](library[i]) end\n  end\n"
                                "  return js_sized(results, library.n)\nend"),
}
HELPER_ORDER = list(HELPERS)

JS_METHODS = {"map": "js_map", "filter": "js_filter", "find": "js_find", "some": "js_some", "every": "js_every",
              "forEach": "js_forEach"}


class Translator:
    def __init__(self, problems):
        self.problems = problems
        self.scopes = []
        self.lines = []
        self.indent = 0
        self.func_depth = 0
        self.loops = []
        self.counter = 0
        self.helpers = set()
        self.top_names = []
        self.agent_calls = 0
        self.parallel_calls = 0
        self.models = set()
        self.efforts = set()
        self.tools = set()
        self.tools_omitted = False
        self.budgets = []
        self.deadlines = []
        self.meta = None

    # bookkeeping
    def problem(self, construct, line):
        self.problems.append((construct, line))

    def fresh(self, base):
        self.counter += 1
        return f"{base}{self.counter}"

    def emit(self, text):
        self.lines.append("  " * self.indent + text)

    def use(self, helper):
        self.helpers.add(helper)
        return helper

    def lookup(self, name):
        return any(name in scope for scope in self.scopes)

    # program
    def program(self, stmts):
        top = []
        for st in stmts:
            if st["k"] == "var" and st.get("export") and any(p == ("id", "meta") for p, _ in st["decls"]):
                self.meta = self.meta_value(st)
                continue
            top.append(st)
        names = []
        for st in top:
            names.extend(declared_names(st))
        names = list(dict.fromkeys(names))
        self.scopes.append(set(names))
        self.top_names = [lua_name(n) for n in names]
        for st in [s for s in top if s["k"] == "fundecl"] + [s for s in top if s["k"] != "fundecl"]:
            self.stmt(st, top=True)
        self.emit("return wf.finish(nil)")
        self.scopes.pop()
        return self.lines

    def meta_value(self, st):
        for pattern, init in st["decls"]:
            if pattern == ("id", "meta") and init is not None and init["k"] == "object":
                values = {}
                for prop in init["props"]:
                    if prop[0] == "prop" and prop[2]["k"] == "str":
                        values[prop[1]] = prop[2]["value"]
                return values
        return {}

    # statements
    def body(self, stmts):
        self.scopes.append(set(declared_names_list(stmts)))
        self.indent += 1
        for st in stmts:
            self.stmt(st)
        self.indent -= 1
        self.scopes.pop()

    def stmt(self, st, top=False):
        k = st["k"]
        if k in ("empty", "unsupported"):
            return
        if k == "expr":
            self.expr_stmt(st["expr"])
        elif k == "var":
            self.var_stmt(st, top)
        elif k == "fundecl":
            self.fundecl(st, top)
        elif k == "return":
            value = self.expr(st["expr"]) if st["expr"] is not None else "nil"
            if self.func_depth == 0:
                self.emit(f"do return wf.finish({value}) end")
            else:
                self.emit(f"do return {value} end")
        elif k == "if":
            self.emit(f"if {self.cond(st['test'])} then")
            self.body(as_list(st["cons"]))
            if st["alt"] is not None:
                self.emit("else")
                self.body(as_list(st["alt"]))
            self.emit("end")
        elif k == "block":
            self.emit("do")
            self.body(st["body"])
            self.emit("end")
        elif k == "while":
            self.emit(f"while {self.cond(st['test'])} do")
            self.loop_body(as_list(st["body"]), declared=[])
            self.emit("end")
        elif k == "forof":
            self.for_of(st)
        elif k == "for":
            self.for_classic(st)
        elif k == "break":
            if not self.loops:
                self.problem("break_outside_loop", st["line"])
            self.emit("break")
        elif k == "continue":
            if not self.loops:
                self.problem("continue_outside_loop", st["line"])
            else:
                self.loops[-1]["continue"] = True
                self.emit(f"goto {self.loops[-1]['label']}")
        elif k == "throw":
            self.use("js_error")
            self.emit(f"wf.fail(\"script_error\", {self.throw_message(st['expr'])})")
        else:
            self.problem(k, st["line"])

    def throw_message(self, expr):
        if expr["k"] == "new" and expr["callee"]["k"] == "id" and expr["callee"]["name"] == "Error":
            args = expr["args"]
            return self.expr(args[0]) if args else lua_quote("error")
        return f"js_str({self.expr(expr)})"

    def var_stmt(self, st, top):
        for pattern, init in st["decls"]:
            if pattern[0] == "id":
                name = lua_name(pattern[1])
                value = self.expr(init) if init is not None else "nil"
                self.emit(f"{name} = {value}" if top else f"local {name} = {value}")
            elif pattern[0] == "obj":
                if init is None:
                    self.problem("destructuring_without_value", st["line"])
                    continue
                temp = self.fresh("_d")
                self.emit(f"local {temp} = {self.expr(init)}")
                for key, name in pattern[1]:
                    target = lua_name(name)
                    self.emit(f"{target} = {temp}[{lua_quote(key)}]" if top
                              else f"local {target} = {temp}[{lua_quote(key)}]")

    def fundecl(self, st, top):
        name = lua_name(st["name"])
        text = self.function_text(st["params"], lambda: self.function_body(st["body"]))
        if not top:
            self.emit(f"local {name}")
        self.emit(f"{name} = {text}")

    def for_of(self, st):
        pattern = st["pattern"]
        if pattern[0] != "id":
            self.problem("destructuring_in_for_of", st["line"])
            return
        it = self.fresh("_it")
        index = self.fresh("_i")
        label = self.fresh("cont")
        self.emit("do")
        self.indent += 1
        self.emit(f"local {it} = {self.expr(st['iter'])}")
        self.emit(f"for {index} = 1, {self.use('js_len')}({it}) do")
        self.indent += 1
        self.emit(f"local {lua_name(pattern[1])} = {it}[{index}]")
        self.scopes.append({pattern[1]})
        self.loop_body(as_list(st["body"]), declared=[], label=label)
        self.scopes.pop()
        self.indent -= 1
        self.emit("end")
        self.indent -= 1
        self.emit("end")

    def for_classic(self, st):
        init = st["init"]
        declared = []
        if init is not None and init["k"] == "var" and init["kind"] != "var":
            declared = declared_names(init)
            if contains_function(st["body"]):
                self.problem("closure_in_classic_for", st["line"])
        self.emit("do")
        self.indent += 1
        self.scopes.append(set(declared))
        if init is not None:
            self.stmt(init)
        test = "true" if st["test"] is None else self.cond(st["test"])
        self.emit(f"while {test} do")
        self.loop_body(as_list(st["body"]), declared=[], label=self.fresh("cont"))
        if st["update"] is not None:
            self.indent += 1
            self.expr_stmt(st["update"])
            self.indent -= 1
        self.emit("end")
        self.scopes.pop()
        self.indent -= 1
        self.emit("end")

    def loop_body(self, stmts, declared, label=None):
        label = label or self.fresh("cont")
        loop = {"label": label, "continue": False}
        self.loops.append(loop)
        self.indent += 1
        self.emit("do")
        self.body(stmts)
        self.emit("end")
        self.indent -= 1
        self.loops.pop()
        if loop["continue"]:
            self.emit(f"::{label}::")

    def expr_stmt(self, node):
        while node["k"] == "await":
            node = node["e"]
        k = node["k"]
        if k == "assign":
            self.assign_stmt(node)
        elif k == "update":
            self.update_stmt(node)
        elif k == "unsupported":
            return
        elif k == "call":
            self.emit(self.expr(node))
        else:
            self.emit(f"local _ = {self.expr(node)}")

    def update_stmt(self, node):
        target = node["target"]
        if target["k"] != "id" or not self.lookup(target["name"]):
            self.problem("update_of_non_variable", node["line"])
            return
        name = lua_name(target["name"])
        sign = "+" if node["op"] == "++" else "-"
        self.emit(f"{name} = {name} {sign} 1")

    def assign_stmt(self, node):
        op = node["op"]
        target = node["target"]
        line = node["line"]
        if op not in ("=", "+=", "-=", "*=", "/=", "%="):
            return
        if target["k"] == "id":
            if not self.lookup(target["name"]):
                self.problem("assignment_to_undeclared:" + target["name"], line)
                return
            name = lua_name(target["name"])
            value = self.expr(node["value"])
            if op != "=":
                value = self.combine(op[:-1], name, value)
            self.emit(f"{name} = {value}")
        elif target["k"] == "member" and is_simple_path(target["obj"]):
            obj = self.prefix(target["obj"])
            value = self.expr(node["value"])
            field = self.field(target["name"])
            if op != "=":
                value = self.combine(op[:-1], f"{obj}{field}", value)
            self.emit(f"{obj}{field} = {value}")
        elif target["k"] == "index" and op == "=":
            self.emit(f"js_set({self.expr(target['obj'])}, {self.expr(target['idx'])}, "
                      f"{self.expr(node['value'])})")
            self.use("js_set")
        else:
            self.problem("assignment_target", line)

    def combine(self, op, left, right):
        if op == "+":
            return f"{self.use('js_add')}({left}, {right})"
        return f"({left} {op} {right})"

    def function_body(self, stmts):
        self.scopes.append(set(declared_names_list(stmts)))
        for st in stmts:
            self.stmt(st)
        self.scopes.pop()

    def function_text(self, params, emit_body):
        """Lua text of a function value. `emit_body` writes its statements; the parameters are in scope."""
        saved = (self.lines, self.indent, self.loops)
        names = [p[1] for p in params if p[0] == "id"]
        self.lines, self.indent, self.loops = [], 0, []
        self.func_depth += 1
        self.scopes.append(set(names))
        self.indent = 1
        emit_body()
        self.indent = 0
        self.scopes.pop()
        self.func_depth -= 1
        body = "\n".join(self.lines)
        self.lines, self.indent, self.loops = saved
        lua_params = ", ".join(lua_name(n) for n in names)
        return f"function({lua_params})\n{body}\n" + "  " * self.indent + "end" if body else \
            f"function({lua_params})\nend"

    # conditions and expressions
    def cond(self, node):
        k = node["k"]
        if k == "bin" and node["op"] in ("===", "!==", "<", ">", "<=", ">="):
            return self.expr(node)
        if k == "bin" and node["op"] in ("&&", "||"):
            op = "and" if node["op"] == "&&" else "or"
            return f"({self.cond(node['l'])} {op} {self.cond(node['r'])})"
        if k == "unary" and node["op"] == "!":
            return f"(not {self.cond(node['e'])})"
        if k == "bool":
            return "true" if node["value"] else "false"
        return f"{self.use('js_truthy')}({self.expr(node)})"

    def expr(self, node):
        if node is None:
            return "nil"
        k = node["k"]
        if k == "num":
            return number_text(node["text"], node["line"], self.problem)
        if k == "str":
            return lua_quote(node["value"])
        if k == "bool":
            return "true" if node["value"] else "false"
        if k == "null":
            return "nil"
        if k == "tmpl":
            return self.template(node)
        if k == "id":
            return self.identifier(node)
        if k == "member":
            if node["name"] == "length":
                return f"{self.use('js_len')}({self.expr(node['obj'])})"
            return f"{self.prefix(node['obj'])}{self.field(node['name'])}"
        if k == "index":
            return self.index(node)
        if k == "call":
            return self.call(node)
        if k == "new":
            return self.new(node)
        if k == "await":
            return self.expr(node["e"])
        if k == "arrow":
            if node["kind"] == "expr":
                return self.function_text(node["params"], lambda: self.emit(f"return {self.expr(node['body'])}"))
            return self.function_text(node["params"], lambda: self.function_body(node["body"]))
        if k == "fnexpr":
            return self.function_text(node["params"], lambda: self.function_body(node["body"]))
        if k == "unary":
            if node["op"] == "!":
                return f"(not {self.cond(node['e'])})"
            if node["op"] == "-":
                return f"(-({self.expr(node['e'])}))"
            self.problem("unary " + node["op"], node["line"])
            return "nil"
        if k == "bin":
            return self.binary(node)
        if k == "cond":
            return (f"{self.use('js_pick')}({self.cond(node['test'])}, "
                    f"function() return {self.expr(node['a'])} end, "
                    f"function() return {self.expr(node['b'])} end)")
        if k == "array":
            if not node["items"]:
                return "json.array({})"
            return "{" + ", ".join(self.expr(item) for item in node["items"]) + "}"
        if k == "object":
            return self.object(node)
        if k == "typeof":
            return f"{self.use('js_typeof')}({self.expr(node['e'])})"
        if k in ("assign", "update"):
            self.problem("assignment_in_expression", node["line"])
            return "nil"
        return "nil"

    def identifier(self, node):
        name = node["name"]
        if self.lookup(name):
            return lua_name(name)
        if name == "args":
            return "args"
        if name in PARALLEL_CALLS:
            self.problem("function_value:" + name, node["line"])
        elif name in KNOWN_GLOBALS:
            self.problem("global_value:" + name, node["line"])
        else:
            self.problem("unknown_identifier:" + name, node["line"])
        return "nil"

    def prefix(self, node):
        text = self.expr(node)
        if node["k"] in ("id", "member", "index", "call") and re.match(r"^[A-Za-z_][A-Za-z0-9_.\[\]\"()+ -]*$", text):
            return text
        return f"({text})"

    def field(self, name):
        if IDENT_RE.match(name) and name not in LUA_RESERVED:
            return f".{name}"
        return f"[{lua_quote(name)}]"

    def index(self, node):
        idx = node["idx"]
        if idx["k"] == "str":
            return f"{self.prefix(node['obj'])}{self.field(idx['value'])}"
        if idx["k"] == "num" and re.match(r"^\d+$", idx["text"]):
            return f"{self.prefix(node['obj'])}[{int(idx['text']) + 1}]"
        return f"{self.use('js_get')}({self.expr(node['obj'])}, {self.expr(idx)})"

    def template(self, node):
        pieces = []
        for part in node["parts"]:
            if part[0] == "s":
                pieces.append(lua_quote(part[1]))
            else:
                pieces.append(f"{self.use('js_str')}({self.expr(part[1])})")
        if not pieces:
            return lua_quote("")
        return "(" + " .. ".join(pieces) + ")"

    def binary(self, node):
        op = node["op"]
        if op == "===":
            return f"({self.expr(node['l'])} == {self.expr(node['r'])})"
        if op == "!==":
            return f"({self.expr(node['l'])} ~= {self.expr(node['r'])})"
        if op in ("<", ">", "<=", ">="):
            return f"({self.expr(node['l'])} {op} {self.expr(node['r'])})"
        if op in ("-", "*", "/", "%"):
            return f"({self.expr(node['l'])} {op} {self.expr(node['r'])})"
        if op == "+":
            left, right = node["l"], node["r"]
            if left["k"] in ("str", "tmpl") or right["k"] in ("str", "tmpl"):
                return (f"({self.use('js_str')}({self.expr(left)}) .. "
                        f"{self.use('js_str')}({self.expr(right)}))")
            return f"{self.use('js_add')}({self.expr(left)}, {self.expr(right)})"
        if op in ("&&", "||", "??"):
            helper = {"&&": "js_and", "||": "js_or", "??": "js_coalesce"}[op]
            right = self.expr(node["r"])
            return f"{self.use(helper)}({self.expr(node['l'])}, function() return {right} end)"
        self.problem("operator " + op, node["line"])
        return "nil"

    def object(self, node):
        if all(prop[0] == "prop" for prop in node["props"]):
            entries = []
            for prop in node["props"]:
                _, key, value, line = prop
                if value["k"] == "null":
                    self.problem("null_property:" + key, line)
                key_text = key if IDENT_RE.match(key) and key not in LUA_RESERVED else f"[{lua_quote(key)}]"
                entries.append(f"{key_text} = {self.expr(value)}")
            return "{" + ", ".join(entries) + "}"
        if any(prop[0] == "bad" for prop in node["props"]):
            return "nil"
        args = ["{}"]
        group = []
        for prop in node["props"]:
            if prop[0] == "spread":
                if group:
                    args.append("{" + ", ".join(group) + "}")
                    group = []
                args.append(self.expr(prop[1]))
            else:
                _, key, value, line = prop
                key_text = key if IDENT_RE.match(key) and key not in LUA_RESERVED else f"[{lua_quote(key)}]"
                group.append(f"{key_text} = {self.expr(value)}")
        if group:
            args.append("{" + ", ".join(group) + "}")
        return f"{self.use('js_extend')}({', '.join(args)})"

    def new(self, node):
        callee = node["callee"]
        if callee["k"] == "id" and callee["name"] == "Error":
            args = node["args"]
            return f"{self.use('js_error')}({self.expr(args[0]) if args else lua_quote('error')})"
        self.problem("new_expression", node["line"])
        return "nil"

    # calls
    def call(self, node):
        callee = node["callee"]
        args = node["args"]
        line = node["line"]
        if callee["k"] == "id":
            name = callee["name"]
            if self.lookup(name):
                return f"{lua_name(name)}({', '.join(self.expr(a) for a in args)})"
            if name == "agent":
                return self.agent_call(args, line)
            if name == "parallel":
                return self.parallel_call(args, line)
            if name in ("phase", "log") and len(args) == 1:
                if name == "phase":
                    return f"wf.phase({self.expr(args[0])})"
                return f"wf.log({self.use('js_str')}({self.expr(args[0])}))"
            if name in ("phase", "log"):
                self.problem(f"arity:{name}", line)
                return "nil"
            if name == "String" and len(args) == 1:
                return f"{self.use('js_str')}({self.expr(args[0])})"
            if name == "Boolean" and len(args) == 1:
                return f"{self.use('js_truthy')}({self.expr(args[0])})"
            if name == "pipeline":
                self.problem("pipeline", line)
            elif name in KNOWN_GLOBALS:
                self.problem("global_call:" + name, line)
            else:
                self.problem("unknown_function:" + name, line)
            self.drain(args)
            return "nil"
        if callee["k"] == "member":
            obj = callee["obj"]
            method = callee["name"]
            if obj["k"] == "id" and not self.lookup(obj["name"]):
                if obj["name"] == "JSON" and method == "stringify" and len(args) == 1:
                    return f"json.encode({self.expr(args[0])})"
                if obj["name"] == "Array" and method == "isArray" and len(args) == 1:
                    return f"(type({self.expr(args[0])}) == \"table\")"
                if obj["name"] == "JSON" and method == "parse" and len(args) == 1:
                    return f"json.decode({self.expr(args[0])})"
                self.problem(f"global_call:{obj['name']}.{method}", line)
                self.drain(args)
                return "nil"
            return self.method_call(obj, method, args, line)
        self.problem("call_of_expression", line)
        return "nil"

    def method_call(self, obj, method, args, line):
        if method in JS_METHODS and len(args) == 1:
            callback = args[0]
            if callback["k"] == "id" and callback["name"] == "Boolean" and method == "filter":
                fn = self.use("js_truthy")
            else:
                fn = self.expr(callback)
            return f"{self.use(JS_METHODS[method])}({self.expr(obj)}, {fn})"
        recv = self.expr(obj)
        if method == "then" and len(args) == 1:
            return f"{self.use('js_then')}({recv}, {self.expr(args[0])})"
        if method == "join" and len(args) <= 1:
            sep = self.expr(args[0]) if args else "nil"
            return f"{self.use('js_join')}({recv}, {sep})"
        if method == "concat" and len(args) == 1:
            return f"{self.use('js_concat')}({recv}, {self.expr(args[0])})"
        if method == "includes" and len(args) == 1:
            return f"{self.use('js_includes')}({recv}, {self.expr(args[0])})"
        if method == "push" and len(args) == 1:
            return f"{self.use('js_push')}({recv}, {self.expr(args[0])})"
        if method == "slice" and len(args) <= 2:
            starts = [self.expr(a) for a in args] + ["nil"] * (2 - len(args))
            return f"{self.use('js_slice')}({recv}, {starts[0]}, {starts[1]})"
        if method == "trim" and not args:
            return f"{self.use('js_trim')}({recv})"
        if method == "split" and len(args) == 1:
            return f"{self.use('js_split')}({recv}, {self.expr(args[0])})"
        if method in ("startsWith", "endsWith") and len(args) == 1:
            return f"{self.use('js_' + method)}({recv}, {self.expr(args[0])})"
        if method in ("toLowerCase", "toUpperCase") and not args:
            return f"string.{'lower' if method == 'toLowerCase' else 'upper'}({recv})"
        self.problem(f"method:{method}", line)
        self.drain(args)
        return "nil"

    def drain(self, nodes):
        """Translates nodes only for the problems they hold, when the call around them is unsupported."""
        for node in nodes:
            self.expr(node)

    def agent_call(self, args, line):
        if not args or len(args) > 2:
            self.problem("agent_arity", line)
            return "nil"
        prompt = self.expr(args[0])
        options = self.options(args[1] if len(args) > 1 else None, line)
        self.agent_calls += 1
        return f"wf.agent({prompt}, {options})"

    def agent_parts(self, call):
        args = call["args"]
        if not args or len(args) > 2:
            self.problem("agent_arity", call["line"])
            return "nil", "nil"
        prompt = self.expr(args[0])
        options = self.options(args[1] if len(args) > 1 else None, call["line"])
        self.agent_calls += 1
        return prompt, options

    def options(self, node, line):
        """The call's options as a table, and the limits they need from the grant."""
        values = {}
        if node is None:
            self.record_grant(values, line)
            return "nil"
        if node["k"] != "object" or any(p[0] != "prop" for p in node["props"]):
            self.problem("dynamic_options", line)
            return "nil"
        for prop in node["props"]:
            key = prop[1]
            if key in ("agentType", "isolation"):
                self.problem("unsupported_option:" + key, prop[3])
            elif key not in AGENT_OPTION_KEYS:
                self.problem("agent_option:" + key, prop[3])
            values[key] = prop[2]
        self.record_grant(values, line)
        return self.expr(node)

    def record_grant(self, values, line):
        model = values.get("model")
        if model is None:
            self.models.add(DEFAULT_MODEL)
        elif model["k"] == "str":
            self.models.add(model["value"])
        else:
            self.problem("dynamic_option:model", line)
        effort = values.get("effort")
        if effort is None:
            self.efforts.add(DEFAULT_EFFORT)
        elif effort["k"] == "str":
            self.efforts.add(effort["value"])
        else:
            self.problem("dynamic_option:effort", line)
        tools = values.get("tools")
        if tools is None:
            self.tools_omitted = True
        else:
            if tools["k"] == "array" and all(item["k"] == "str" for item in tools["items"]):
                self.tools.update(item["value"] for item in tools["items"])
            else:
                self.problem("dynamic_option:tools", line)
        budget = values.get("max_budget_usd")
        if budget is None:
            self.budgets.append(DEFAULT_BUDGET_USD)
        elif budget["k"] == "num":
            self.budgets.append(float(budget["text"]))
        else:
            self.problem("dynamic_option:max_budget_usd", line)
        deadline = values.get("deadline_ms")
        if deadline is None:
            self.deadlines.append(DEFAULT_DEADLINE_MS)
        elif deadline["k"] == "num":
            self.deadlines.append(int(float(deadline["text"])))
        else:
            self.problem("dynamic_option:deadline_ms", line)

    def parallel_call(self, args, line):
        if not args or len(args) > 2:
            self.problem("parallel_arity", line)
            return "nil"
        self.parallel_calls += 1
        opts = "nil"
        if len(args) == 2:
            option = args[1]
            if option["k"] == "object" and all(p[0] == "prop" and p[1] == "concurrency" for p in option["props"]):
                opts = self.expr(option)
            else:
                self.problem("parallel_option", line)
        return f"{self.use('js_parallel')}({self.thunk_list(args[0], line)}, {opts})"

    def thunk_list(self, node, line):
        if node["k"] == "array":
            return "{" + ", ".join(self.thunk_item(item) for item in node["items"]) + "}"
        if node["k"] == "call" and node["callee"]["k"] == "member" and node["callee"]["name"] == "map" \
                and len(node["args"]) == 1 and node["args"][0]["k"] == "arrow" \
                and node["args"][0]["kind"] == "expr":
            arrow = node["args"][0]
            callback = self.function_text(arrow["params"],
                                          lambda: self.emit(f"return {self.thunk_item(arrow['body'])}"))
            return f"{self.use('js_map')}({self.expr(node['callee']['obj'])}, {callback})"
        self.problem("parallel_argument", line)
        return "nil"

    def thunk_item(self, node):
        if node["k"] == "arrow" and node["kind"] == "expr" and not node["params"]:
            return self.thunk_function(node)
        self.problem("parallel_item_not_thunk", node["line"])
        return "nil"

    def thunk_function(self, arrow):
        body = unwrap_await(arrow["body"])
        if is_agent_call(body) and not self.lookup("agent"):
            prompt, options = self.agent_parts(body)
            return self.function_text([], lambda: self.emit(f"return {prompt}, {options}"))
        if body["k"] == "call" and body["callee"]["k"] == "member" and body["callee"]["name"] == "then" \
                and len(body["args"]) == 1 and is_agent_call(unwrap_await(body["callee"]["obj"])):
            prompt, options = self.agent_parts(unwrap_await(body["callee"]["obj"]))
            post = body["args"][0]
            if post["k"] == "arrow" and post["kind"] == "expr" and len(post["params"]) <= 1:
                post_text = self.function_text(post["params"],
                                               lambda: self.emit(f"return {self.expr(post['body'])}"))
                return self.function_text([], lambda: self.emit(f"return {prompt}, {options}, {post_text}"))
            self.problem("then_argument", body["line"])
            return "nil"
        self.problem("parallel_item_not_agent_call", arrow["line"])
        return "nil"


# --- Helpers over the tree ----------------------------------------------------------------------------------------------

def as_list(stmt):
    return stmt["body"] if stmt["k"] == "block" else [stmt]


def pattern_names(pattern):
    if pattern[0] == "id":
        return [pattern[1]]
    if pattern[0] == "obj":
        return [name for _, name in pattern[1]]
    return []


def declared_names(st):
    if st["k"] == "var":
        names = []
        for pattern, _ in st["decls"]:
            names.extend(pattern_names(pattern))
        return names
    if st["k"] == "fundecl":
        return [st["name"]]
    return []


def declared_names_list(stmts):
    names = []
    for st in stmts:
        names.extend(declared_names(st))
    return names


def contains_function(node):
    if isinstance(node, dict):
        if node.get("k") in ("arrow", "fnexpr", "fundecl"):
            return True
        return any(contains_function(v) for v in node.values())
    if isinstance(node, (list, tuple)):
        return any(contains_function(v) for v in node)
    return False


def unwrap_await(node):
    while node["k"] == "await":
        node = node["e"]
    return node


def is_agent_call(node):
    return node["k"] == "call" and node["callee"]["k"] == "id" and node["callee"]["name"] == "agent"


def is_simple_path(node):
    if node["k"] == "id":
        return True
    if node["k"] == "member":
        return is_simple_path(node["obj"])
    return False


def number_text(text, line, problem):
    cleaned = text.replace("_", "")
    try:
        if cleaned[:2].lower() == "0x":
            return str(int(cleaned, 16))
        if re.fullmatch(r"\d+", cleaned):
            return str(int(cleaned))
        value = float(cleaned)
        return repr(value)
    except ValueError:
        problem("number " + text, line)
        return "nil"


# --- Assembly -----------------------------------------------------------------------------------------------------------

def translate(src: str, name: str | None, version: int, repository: str | None):
    """Translate a script. Returns a dict: `problems` (construct, line), `files` (name to text) when there are none."""
    problems: list = []
    try:
        program = parse(src, problems)
    except ParseError as error:
        return {"ok": False, "error": f"cannot read the script: {error} (line {error.line})", "problems": problems}
    translator = Translator(problems)
    body = translator.program(program)
    if problems:
        return finish_report(problems, translator)

    meta = translator.meta or {}
    bundle_name = name or meta.get("name")
    if not bundle_name:
        return {"ok": False, "error": "the script has no meta.name: pass --name", "problems": problems}
    header = [
        f"-- Generated by plugins/centurion/skills/author-workflow/translate/js2lua.py (ADR-0090) from a Claude Code",
        f"-- workflow script{': ' + meta['description'] if meta.get('description') else ''}.",
        "-- Do not edit by hand: change the script and translate it again.",
        "-- Install centurion-agent-call@1 (library/agent-call) beside this bundle when it calls parallel.",
        "local wf = require(\"centurion.workflow\")",
    ]
    prelude = []
    needed = set()
    pending = list(translator.helpers)
    while pending:
        helper = pending.pop()
        if helper in needed:
            continue
        needed.add(helper)
        pending.extend(HELPERS[helper][0])
    for helper in HELPER_ORDER:
        if helper in needed:
            prelude.append(HELPERS[helper][1])
    main = header + prelude + ["local args = json.decode(workflow.input())"]
    if translator.top_names:
        main.append("local " + ", ".join(translator.top_names))
    main.extend(body)
    main_text = "\n".join(main) + "\n"

    manifest = {
        "schema_version": 1,
        "name": bundle_name,
        "version": version,
        "entry": "main.lua",
        "lua_version": "5.5",
        "engine_version": "lua-5.5-v11",
        "input_contract": {"schema_version": 1, "additional_properties": True, "required": {}},
        "authorized_principals": ["local"],
    }
    calls = translator.agent_calls + translator.parallel_calls
    if calls:
        if repository is None:
            return {"ok": False, "error": "the script calls agent or parallel: pass --repository", "problems": []}
        limits = {
            "repository": repository,
            "vendors": ["claude"],
            "models": sorted(translator.models),
            "efforts": sorted(translator.efforts),
            "max_budget_usd": max(translator.budgets),
            "max_deadline_ms": max(translator.deadlines),
        }
        # The grant must list all seven limits. A call that names no tools uses the read-only set, so the grant
        # holds it as well (ADR-0090 section 3).
        if translator.tools_omitted:
            translator.tools.update(DEFAULT_TOOLS)
        limits["tools"] = sorted(translator.tools)
        manifest["grants"] = [{"capability": "agent.run", "limits": limits}]
    return {
        "ok": True,
        "name": bundle_name,
        "problems": [],
        "files": {"bundle.json": json.dumps(manifest, indent=2) + "\n", "main.lua": main_text},
        "agent_calls": translator.agent_calls,
        "parallel_calls": translator.parallel_calls,
    }


def finish_report(problems, translator):
    return {"ok": False, "error": None, "problems": problems, "agent_calls": translator.agent_calls,
            "parallel_calls": translator.parallel_calls}


def main(argv=None):
    parser = argparse.ArgumentParser(description="Translate a Claude Code workflow script into a Centurion bundle.")
    parser.add_argument("script", type=Path)
    parser.add_argument("--out", type=Path, help="bundle directory to write (only when nothing is unsupported)")
    parser.add_argument("--name", help="bundle name (default: meta.name)")
    parser.add_argument("--version", type=int, default=1)
    parser.add_argument("--repository", help="absolute path of the repository the agent grant names")
    parser.add_argument("--json", action="store_true", help="print the report as JSON")
    args = parser.parse_args(argv)

    src = args.script.read_text(encoding="utf-8")
    result = translate(src, args.name, args.version, args.repository)
    problems = [{"construct": c, "line": l} for c, l in dict.fromkeys(result.get("problems", []))]
    report = {"script": str(args.script), "ok": result["ok"], "error": result.get("error"),
              "unsupported": problems, "bundle": None}
    if result["ok"] and args.out is not None:
        args.out.mkdir(parents=True, exist_ok=True)
        for filename, text in result["files"].items():
            (args.out / filename).write_text(text, encoding="utf-8")
        report["bundle"] = str(args.out)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        if result.get("error"):
            print(f"error: {result['error']}")
        for item in problems:
            print(f"unsupported: {item['construct']} (line {item['line']})")
        if result["ok"]:
            print(f"translated {args.script.name} as {result['name']}" +
                  (f" into {report['bundle']}" if report["bundle"] else ""))
    if result.get("error") and not problems:
        return 1
    if problems:
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
