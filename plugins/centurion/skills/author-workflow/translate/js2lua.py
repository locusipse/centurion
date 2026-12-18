#!/usr/bin/env python3
"""Translate a Claude Code dynamic workflow script into a Centurion bundle.

    js2lua.py SCRIPT.js --out DIR --repository ABSOLUTE_PATH [--name NAME] [--version N] [--json]
                [--default-model MODEL] [--default-effort EFFORT] [--default-vendor claude|codex]
                [--command-prefix "make test" ...] [--strict]
    js2lua.py --catalogue DIR [--default-model MODEL] [--default-effort EFFORT] [--repository PATH] [--json] ...

The script is JavaScript in the form Claude Code's workflow runner reads: `export const meta`, a body that calls
`agent()`, `parallel()`, `phase()`, `log()` and reads `args`. The output is a bundle directory (bundle.json and
main.lua) that requires `centurion.workflow` and needs `centurion-agent-call@2` installed beside it. The
grant is `agent.run`'s version 2 limits, keyed by vendor: a call runs on Claude Code unless its
literal `vendor` option, a Centurion extension, or `--default-vendor` names Codex. `--command-prefix` turns a call's
`Bash` tool into commands under the grant. `--catalogue DIR` translates every `.js` script under a directory into a
temporary directory and prints, per script, `translated` or its unsupported constructs, and the totals per construct and
meaning change; it installs and runs nothing.

Nothing is dropped silently. Every construct the translator does not handle is recorded with its line, and when there
is any, no bundle is written: the exit status is 2 and the report names each construct. A file that is not readable
JavaScript, and an invalid command-line value, exit 1. Exit 0 means a bundle was written.

A translation that succeeds can still mean something different from the script. Each difference is a named "meaning
change" in the report and in the `main.lua` header (names only); `--strict` makes any of them block like an unsupported
construct. Text from the script never enters `main.lua` unsanitised: construct names are limited
to `[A-Za-z0-9_:.-]`, header text is one line of printable ASCII, and a Lua string literal escapes every byte outside
printable ASCII.

Standard library only: the tokenizer and the recursive-descent parser below read the subset of
JavaScript that workflow scripts use.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import tempfile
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
AGENT_OPTION_KEYS = {"vendor", "model", "effort", "tools", "system", "schema", "max_budget_usd", "deadline_ms", "label",
                     "phase"}
# The library's defaults: a call that names none of these uses them, so the grant must allow them.
DEFAULT_MODEL = "haiku"
DEFAULT_EFFORT = "low"
DEFAULT_BUDGET_USD = 1
DEFAULT_DEADLINE_MS = 600000
# The read-only set: the tools of a call that names none and whose prompt carries another agent's output.
DEFAULT_TOOLS = ("Read", "Grep", "Glob")
# The tools of any other call that names none: the file tools the host may grant, edits in the worktree included.
IMPLICIT_TOOLS = ("Read", "Grep", "Glob", "Edit", "Write")
IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
# The tools the host may grant, and the two that change files.
ALLOWED_TOOLS = ("Read", "Grep", "Glob", "Edit", "Write")
WRITE_TOOLS = ("Edit", "Write")
EFFORTS = ("low", "medium", "high", "xhigh", "max")
# The vendors of agent.run version 2, in the order the grant lists them.
VENDORS = ("claude", "codex")
# A command prefix of the Claude commands grant: 1 to 32 prefixes of 1 to 8 tokens, each token 1
# to 128 characters with no shell metacharacter, space or glob.
COMMAND_TOKEN_RE = re.compile(r"^[A-Za-z0-9._/=:@+-]{1,128}$")
MAX_COMMAND_PREFIXES = 32
MAX_COMMAND_TOKENS = 8
MODEL_RE = re.compile(r"^[A-Za-z0-9._-]{1,64}$")
BUNDLE_NAME_RE = re.compile(r"^[a-z][a-z0-9-]{0,63}$")
UNSAFE_NAME_CHARS = re.compile(r"[^A-Za-z0-9_:.\-]")
NAME_LIMIT = 80
HEADER_LIMIT = 120
# Operator names in the report: words, so that the safe character set of a name keeps them readable.
OPERATOR_WORDS = {"|": "or", "&": "and", "^": "xor", "<": "lt", ">": "gt", "=": "eq", "!": "not", "+": "plus",
                  "-": "minus", "*": "star", "/": "slash", "%": "mod", "~": "tilde", "?": "q", ".": "dot"}


# Heuristics on the literal text of a prompt: they have false positives and false negatives.
SHELL_RE = re.compile(
    r"\b(?:run|runs|running|execute|executes|invoke)\b[^.\n]{0,40}?\b(?:tests?|test suite|commands?|scripts?|build|"
    r"linter|compiler|shell|bash|npm|npx|make|git|pytest|cargo)\b"
    r"|\b(?:npm|npx|pnpm|yarn)\s+(?:run|test|install|ci|build|exec|start)\b"
    r"|\b(?:pytest|ctest|cmake|docker|kubectl|curl|wget)\b"
    r"|\b(?:cargo\s+(?:test|build|run|check|clippy)|go\s+(?:test|build|vet|run)|make\s+(?:test|build|check|all|install|lint))\b"
    r"|\bgit\s+(?:status|diff|log|show|blame|commit|checkout|branch|grep|ls-files|rev-parse|fetch|push|pull|merge|"
    r"rebase|stash|worktree|add|reset|clone)\b"
    r"|\b(?:shell|bash|terminal)\s+(?:command|script|session)s?\b|\bcommand[- ]line\b|(?:^|\n)\s*\$ \w",
    re.IGNORECASE)
ROOT_DIRS = ("etc", "usr", "var", "tmp", "home", "Users", "opt", "root", "dev", "bin", "sbin", "lib", "private", "mnt",
             "Volumes", "proc", "sys", "srv", "Library", "Applications")
ABS_PATH_RE = re.compile(r"(?<![\w.:/~$@-])/((?:[A-Za-z0-9._@+-]+/)*[A-Za-z0-9._@+-]+)")
HOME_RE = re.compile(r"(?<![\w.:/~-])~/")
PARENT_RE = re.compile(r"(?<![\w.])\.\./")


def safe_name(text) -> str:
    """A construct name that is safe in the report, in --json and in a comment: only `[A-Za-z0-9_:.-]`, at most 80
    characters. Every other character, control characters and non-ASCII text included, becomes `_`."""
    return UNSAFE_NAME_CHARS.sub("_", str(text))[:NAME_LIMIT]


def header_text(text: str) -> str:
    """Script text for one comment line: printable ASCII only, whitespace collapsed, at most 120 characters."""
    plain = "".join(ch if 32 <= ord(ch) < 127 else " " for ch in text)
    return " ".join(plain.split())[:HEADER_LIMIT]


def operator_name(op: str) -> str:
    if op == "==":
        return "loose_equality"
    if op == "!=":
        return "loose_inequality"
    if op.isalpha():
        return "operator:" + op
    return "operator:" + "_".join(OPERATOR_WORDS.get(ch, "x") for ch in op)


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
        elif 32 <= ord(ch) < 127:
            out.append(ch)
        else:
            # Every byte outside printable ASCII is a three-digit decimal escape, so no script text outside that
            # range reaches main.lua and a digit after the escape cannot join it.
            out.extend("\\%03d" % byte for byte in ch.encode("utf-8", "surrogatepass"))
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
        if (ch.isascii() and ch.isalpha()) or ch in "_$":
            m = ID_RE.match(src, i)
            toks.append(Tok("id", m.group(), start, nl))
            i = m.end()
        elif ch in "0123456789" or (ch == "." and i + 1 < n and src[i + 1] in "0123456789"):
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
        """Parses `try`, `catch` and `finally`. The translator decides whether the shape is the one fallback that
        translates; any other shape is recorded as `try_catch`."""
        line = self.expect("try").line
        block = self.block()
        handler = None
        param = None
        if self.eat("catch"):
            if self.eat("("):
                param = self.binding()
                self.expect(")")
            handler = self.block()
        has_finally = False
        if self.eat("finally"):
            has_finally = True
            self.block()
        return {"k": "try", "block": block, "handler": handler, "param": param, "finally": has_finally, "line": line}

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
                self.problem(operator_name(tok.value), tok.line)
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
                self.problem(operator_name(op), tok.line)
            right = self.binary(prec + 1)
            left = {"k": "bin", "op": op, "l": left, "r": right, "line": tok.line}

    def unary(self):
        tok = self.peek()
        if tok.kind == "punc" and tok.value in ("!", "-", "+", "~"):
            self.next()
            if tok.value in ("+", "~"):
                self.problem(operator_name(tok.value), tok.line)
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
                items.append({"k": "spread", "e": self.assignment(), "line": tok.line})
            else:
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
    "js_sized": (["js_lengths"], "local function js_sized(t, n)\n  js_lengths[t] = n\n  if n == 0 then json.array(t) end\n  return t\nend"),
    "js_len": (["js_lengths"], "local function js_len(v)\n  if type(v) == \"string\" then return #v end\n"
                               "  return js_lengths[v] or #v\nend"),
    "js_is_array": (["js_lengths"], """local function js_is_array(v)
  return type(v) == "table" and (js_lengths[v] ~= nil or v[1] ~= nil
    or (next(v) == nil and json.encode(v) == "[]"))
end"""),
    "js_str": (["js_len", "js_is_array"], """local function js_str(v)
  if v == nil then return "null" end
  local t = type(v)
  if t == "string" then return v end
  if t == "boolean" then return tostring(v) end
  if t == "number" then
    if math.type(v) == "float" and v == math.floor(v) then
      return string.format("%d", v)
    end
    return tostring(v)
  end
  if t == "table" then
    if not js_is_array(v) then return "[object Object]" end
    local parts = {}
    for i = 1, js_len(v) do
      local item = v[i]
      if item == nil then parts[i] = "" else parts[i] = js_str(item) end
    end
    return table.concat(parts, ",")
  end
  return tostring(v)
end"""),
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
    "js_spread": (["js_len", "js_sized", "js_is_array"], """local function js_spread(parts)
  local out = {}
  local n = 0
  for i = 1, #parts do
    local part = parts[i]
    local list = part.run
    if list == nil then
      list = part.spread
      if not js_is_array(list) then
        wf.fail("spread_of_non_array", "an array spread over a value that is not an array")
      end
    end
    for j = 1, js_len(list) do
      n = n + 1
      out[n] = list[j]
    end
  end
  return js_sized(out, n)
end"""),
    "js_flatMap": (["js_len", "js_sized", "js_is_array"], """local function js_flatMap(list, f)
  local out = {}
  local n = 0
  for i = 1, js_len(list) do
    local r = f(list[i], i - 1)
    if js_is_array(r) then
      for j = 1, js_len(r) do
        n = n + 1
        out[n] = r[j]
      end
    else
      n = n + 1
      out[n] = r
    end
  end
  return js_sized(out, n)
end"""),
    "js_set_new": (["js_len", "js_sized", "js_is_array"], """local function js_set_new(list)
  local out = {}
  local n = 0
  if list ~= nil then
    if not js_is_array(list) then
      wf.fail("set_of_non_array", "new Set over a value that is not an array")
    end
    local seen = {}
    for i = 1, js_len(list) do
      local v = list[i]
      local t = type(v)
      if (t ~= "string" and t ~= "number" and t ~= "boolean") or v ~= v then
        wf.fail("set_of_non_primitive", "a Set holds only strings, numbers and booleans")
      end
      if not seen[v] then
        seen[v] = true
        n = n + 1
        out[n] = v
      end
    end
  end
  return js_sized(out, n)
end"""),
    "js_set_add": (["js_len", "js_lengths"], """local function js_set_add(set, v)
  local t = type(v)
  if (t ~= "string" and t ~= "number" and t ~= "boolean") or v ~= v then
    wf.fail("set_of_non_primitive", "a Set holds only strings, numbers and booleans")
  end
  local n = js_len(set)
  for i = 1, n do
    if set[i] == v then return set end
  end
  set[n + 1] = v
  js_lengths[set] = n + 1
  return set
end"""),
    "js_sort": (["js_len", "js_str"], """local function js_sort(list)
  local n = js_len(list)
  local items = {}
  local m = 0
  for i = 1, n do
    local v = list[i]
    if v == nil or type(v) == "table" then
      wf.fail("sort_of_non_primitive", "sort without a comparator over a value that is not a string, number or boolean")
    end
    m = m + 1
    items[m] = { key = js_str(v), pos = m, value = v }
  end
  table.sort(items, function(a, b)
    if a.key ~= b.key then return a.key < b.key end
    return a.pos < b.pos
  end)
  for i = 1, m do list[i] = items[i].value end
  return list
end"""),
    "js_stringify": (["js_len", "js_is_array"], """local function js_stringify(value, indent)
  local unit = ""
  if type(indent) == "number" then
    unit = string.rep(" ", math.max(0, math.min(10, math.floor(indent))))
  elseif type(indent) == "string" then
    unit = string.sub(indent, 1, 10)
  end
  local compact = unit == ""
  local nl = compact and "" or "\\n"
  local colon = compact and ":" or ": "
  local function walk(v, pad)
    if v == nil then return "null" end
    if type(v) ~= "table" then return json.encode(v) end
    local inner = pad .. unit
    local parts = {}
    if js_is_array(v) then
      local n = js_len(v)
      if n == 0 then return "[]" end
      for i = 1, n do parts[i] = inner .. walk(v[i], inner) end
      return "[" .. nl .. table.concat(parts, "," .. nl) .. nl .. pad .. "]"
    end
    local keys = {}
    for k in pairs(v) do keys[#keys + 1] = k end
    table.sort(keys, function(a, b) return tostring(a) < tostring(b) end)
    if #keys == 0 then return "{}" end
    for i = 1, #keys do
      parts[i] = inner .. json.encode(tostring(keys[i])) .. colon .. walk(v[keys[i]], inner)
    end
    return "{" .. nl .. table.concat(parts, "," .. nl) .. nl .. pad .. "}"
  end
  return walk(value, "")
end"""),
    "js_keys": (["js_len", "js_sized", "js_is_array"], """local function js_keys(obj)
  if type(obj) ~= "table" then
    wf.fail("object_keys_of_non_object", "Object.keys or Object.entries over a value that is not an object")
  end
  local keys = {}
  if js_is_array(obj) then
    for i = 1, js_len(obj) do keys[i] = tostring(i - 1) end
  else
    for k in pairs(obj) do keys[#keys + 1] = tostring(k) end
    table.sort(keys)
  end
  return js_sized(keys, #keys)
end"""),
    "js_entries": (["js_len", "js_sized", "js_is_array", "js_keys"], """local function js_entries(obj)
  local keys = js_keys(obj)
  local indexed = js_is_array(obj)
  local out = {}
  for i = 1, js_len(keys) do
    local v
    if indexed then v = obj[i] else v = obj[keys[i]] end
    out[i] = js_sized({ keys[i], v }, 2)
  end
  return js_sized(out, js_len(keys))
end"""),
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
              "forEach": "js_forEach", "flatMap": "js_flatMap"}
# The values a Set may hold and the node kinds that are never one.
SET_VALUE_KINDS = ("str", "num", "bool", "tmpl")
NEVER_NIL_KINDS = ("str", "num", "bool", "tmpl", "object", "array", "arrow", "fnexpr", "regex")
NON_PRIMITIVE_KINDS = ("object", "array", "arrow", "fnexpr", "new", "regex")


class Translator:
    def __init__(self, problems, repository=None, default_model=None, default_effort=None, default_vendor=None,
                 command_prefixes=None):
        self.problems = problems
        self.repository = repository
        self.default_model = default_model
        self.default_effort = default_effort
        self.default_vendor = default_vendor
        self.command_prefixes = command_prefixes or []
        self.meaning = []  # (name, line): differences of meaning the translation cannot remove
        self.tainted = set()  # names that hold another agent's output
        self.literals = {}  # names of constants that hold literal text, for the prompt heuristics
        self.parallel_depth = 0
        self.claimed = set()  # agent calls a statement emitted a nil check for, or the script checks itself
        self.tails = []  # the statements that follow the one being translated, innermost list last
        self.scopes = []
        self.tries_seen = set()  # the `try` statements the translator reached, as the others sit in code it does not emit
        self.set_names = []  # (scope, name) of the variables that hold a `new Set(...)`
        self.lines = []
        self.indent = 0
        self.func_depth = 0
        self.loops = []
        self.counter = 0
        self.helpers = set()
        self.top_names = []
        self.agent_calls = 0
        self.parallel_calls = 0
        self.vendors = set()
        self.models = {}  # vendor to its models
        self.efforts = {}
        self.tools = set()
        self.budgets = []  # Claude's calls only: Codex has no budget
        self.commands = set()  # the vendors whose calls need the grant's `commands` entry
        self.deadlines = []
        self.meta = None

    # bookkeeping
    def problem(self, construct, line):
        self.problems.append((construct, line))

    def meaning_change(self, name, line):
        self.meaning.append((name, line))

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
        self.pretaint(stmts)
        self.run([s for s in top if s["k"] == "fundecl"] + [s for s in top if s["k"] != "fundecl"], top=True)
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

    def report_unreached_tries(self, tree):
        """A `try` inside code that is not translated (an arrow that is not a thunk, say) is named like any other."""
        if isinstance(tree, dict):
            if tree.get("k") == "try" and id(tree) not in self.tries_seen:
                self.problem("try_catch", tree["line"])
            for value in tree.values():
                self.report_unreached_tries(value)
        elif isinstance(tree, (list, tuple)):
            for value in tree:
                self.report_unreached_tries(value)

    # statements
    def run(self, stmts, top=False):
        """Translates a statement list. While a statement is translated, the statements after it are in `tails`, which
        is where the script's own check of an agent result is looked for."""
        for index, st in enumerate(stmts):
            self.tails.append(stmts[index + 1:])
            try:
                self.stmt(st, top)
            finally:
                self.tails.pop()

    def body(self, stmts):
        self.scopes.append(set(declared_names_list(stmts)))
        self.indent += 1
        self.run(stmts)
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
            if st["expr"] is not None and self.is_agent_statement_call(st["expr"]):
                self.agent_value(st["expr"], st["line"], returning=True)
                return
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
        elif k == "try":
            self.try_stmt(st)
        else:
            self.problem(k, st["line"])

    # try { x = await agent(...) } catch { x = EXPR }: the one shape of try that translates
    def try_fallback_parts(self, st):
        """The parts of the fallback shape, or None for any other shape (a near miss stays `try_catch`)."""
        if st["finally"] or st["handler"] is None or len(st["block"]) != 1 or len(st["handler"]) != 1:
            return None
        first, second = st["block"][0], st["handler"][0]
        if first["k"] != "expr" or second["k"] != "expr":
            return None
        attempt, fallback = first["expr"], second["expr"]
        for node in (attempt, fallback):
            if node["k"] != "assign" or node["op"] != "=" or node["target"]["k"] != "id":
                return None
        name = attempt["target"]["name"]
        if fallback["target"]["name"] != name or not self.lookup(name):
            return None
        call = unwrap_await(attempt["value"])
        if not is_agent_call(call) or self.lookup("agent"):
            return None
        param = st["param"]
        if param is not None and (param[0] != "id" or mentions_name(fallback["value"], param[1])):
            return None
        if param is not None and param[1] == name:
            return None
        if contains_call_of(fallback["value"], ("agent", "parallel")):
            return None
        return name, call, fallback["value"]

    def try_stmt(self, st):
        self.tries_seen.add(id(st))
        parts = self.try_fallback_parts(st)
        if parts is None:
            self.problem("try_catch", st["line"])
            return
        name, call, fallback = parts
        target = lua_name(name)
        self.claimed.add(id(call))
        self.emit(f"{target} = {self.expr(call)}")
        self.emit(f"if {target} == nil then")
        self.indent += 1
        self.emit(f"{target} = {self.expr(fallback)}")
        self.indent -= 1
        self.emit("end")
        self.taint([name], call)
        self.taint([name], fallback)
        self.meaning_change("try_fallback", st["line"])

    def throw_message(self, expr):
        if expr["k"] == "new" and expr["callee"]["k"] == "id" and expr["callee"]["name"] == "Error":
            args = expr["args"]
            return self.expr(args[0]) if args else lua_quote("error")
        return f"js_str({self.expr(expr)})"

    def var_stmt(self, st, top):
        for pattern, init in st["decls"]:
            if pattern[0] == "id":
                name = lua_name(pattern[1])
                if init is not None and self.is_agent_statement_call(init):
                    self.agent_assign(pattern[1], init, declare=not top)
                    self.taint(pattern_names(pattern), init)
                    continue
                if init is not None and self.is_set_new(init):
                    self.emit(f"{name} = {self.set_new(init)}" if top else f"local {name} = {self.set_new(init)}")
                    self.bind_set(pattern[1])
                    self.taint(pattern_names(pattern), init)
                    continue
                value = self.expr(init) if init is not None else "nil"
                self.emit(f"{name} = {value}" if top else f"local {name} = {value}")
                self.taint(pattern_names(pattern), init)
                if st["kind"] == "const" and init is not None and init["k"] in ("str", "tmpl"):
                    self.literals[pattern[1]] = self.literal_text(init)
            elif pattern[0] == "obj":
                if init is None:
                    self.problem("destructuring_without_value", st["line"])
                    continue
                self.taint(pattern_names(pattern), init)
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
        self.taint([pattern[1]], st["iter"])
        it = self.fresh("_it")
        index = self.fresh("_i")
        label = self.fresh("cont")
        self.emit("do")
        self.indent += 1
        iterable = self.set_operand(st["iter"]) if self.is_set_operand(st["iter"]) else self.expr(st["iter"])
        self.emit(f"local {it} = {iterable}")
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
        if self.is_agent_statement_call(node):
            self.agent_value(node, node["line"])
            return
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
            if self.is_set(target["name"]):
                if op == "=" and self.is_set_new(node["value"]):
                    self.emit(f"{name} = {self.set_new(node['value'])}")
                else:
                    self.problem("set_used_as_value", line)
                return
            if op == "=" and self.is_agent_statement_call(node["value"]):
                self.agent_assign(target["name"], node["value"], declare=False)
                self.taint([target["name"]], node["value"])
                return
            value = self.expr(node["value"])
            if op != "=":
                value = self.combine(op[:-1], name, value)
            self.emit(f"{name} = {value}")
            self.taint([target["name"]], node["value"])
        elif target["k"] == "member" and is_simple_path(target["obj"]):
            obj = self.prefix(target["obj"])
            value = self.expr(node["value"])
            field = self.field(target["name"])
            if op != "=":
                value = self.combine(op[:-1], f"{obj}{field}", value)
            self.emit(f"{obj}{field} = {value}")
            self.taint([path_root(target["obj"])], node["value"])
        elif target["k"] == "index" and op == "=":
            self.emit(f"js_set({self.expr(target['obj'])}, {self.expr(target['idx'])}, "
                      f"{self.expr(node['value'])})")
            self.use("js_set")
        else:
            self.problem("assignment_target", line)

    # agent results: a failed call throws in Claude Code and returns nil here, so a result the script does not check
    # itself is checked after the call and ends the run through wf.fail
    def is_agent_statement_call(self, node):
        return is_agent_call(unwrap_await(node)) and not self.lookup("agent")

    def has_own_check(self, name):
        """Whether the script checks `name` itself before it first reads it. A check after a read comes too late: the
        read has already failed on a nil result."""
        stmts = [st for tail in reversed(self.tails) for st in tail]
        return first_use_of(stmts, name) == "check"

    def failure_message(self, reply, line):
        text = lua_quote(f"agent call at line {line} did not complete: ")
        return (f"{text} .. {self.use('js_str')}({reply} and {reply}.outcome) .. \": \" .. "
                f"{self.use('js_str')}({reply} and {reply}.reason)")

    def emit_nil_check(self, value, reply, line):
        self.emit(f"if {value} == nil then")
        self.emit(f"  wf.fail(\"agent_failed\", {self.failure_message(reply, line)})")
        self.emit("end")

    def agent_assign(self, js_name, node, declare):
        """`x = await agent(...)`: assigns the result, and ends the run when it is nil and the script never checks it."""
        call = unwrap_await(node)
        self.claimed.add(id(call))
        text = self.expr(call)
        name = lua_name(js_name)
        if self.has_own_check(js_name):
            self.emit(f"local {name} = {text}" if declare else f"{name} = {text}")
            return
        reply = self.fresh("_r")
        if declare:
            self.emit(f"local {name}")
        self.emit("do")
        self.indent += 1
        self.emit(f"local {reply}")
        self.emit(f"{name}, {reply} = {text}")
        self.emit_nil_check(name, reply, call["line"])
        self.indent -= 1
        self.emit("end")

    def agent_value(self, node, line, returning=False):
        """An agent call whose value is returned or dropped: the same check, on a temporary."""
        call = unwrap_await(node)
        self.claimed.add(id(call))
        text = self.expr(call)
        value, reply = self.fresh("_v"), self.fresh("_r")
        self.emit("do")
        self.indent += 1
        self.emit(f"local {value}, {reply} = {text}")
        self.emit_nil_check(value, reply, call["line"])
        if returning:
            self.emit(f"return wf.finish({value})" if self.func_depth == 0 else f"return {value}")
        self.indent -= 1
        self.emit("end")

    # untrusted input: another agent's output is untrusted, followed by name, template, concatenation and
    # JSON.stringify
    def refs_taint(self, node):
        if isinstance(node, dict):
            if node.get("k") == "id" and node["name"] in self.tainted:
                return True
            if node.get("k") == "call" and node["callee"]["k"] == "id" and \
                    node["callee"]["name"] in ("agent", "parallel", "pipeline"):
                return True
            return any(self.refs_taint(v) for v in node.values())
        if isinstance(node, (list, tuple)):
            return any(self.refs_taint(v) for v in node)
        return False

    def pretaint(self, program):
        """Marks, before anything is translated, every name that may hold another agent's output anywhere in the script,
        by name and regardless of scope or order, until nothing changes. A loop that feeds one round's answer into the
        next round's prompt is then tainted at its first call too. Marking too much only keeps a call read-only."""
        functions = {}  # name to its parameter lists, for a call that passes a tainted argument

        def collect(node):
            if isinstance(node, dict):
                if node.get("k") == "fundecl":
                    functions.setdefault(node["name"], []).append(node["params"])
                if node.get("k") == "var":
                    for pattern, init in node["decls"]:
                        if pattern[0] == "id" and init is not None and init["k"] in ("arrow", "fnexpr"):
                            functions.setdefault(pattern[1], []).append(init["params"])
                for value in node.values():
                    collect(value)
            elif isinstance(node, (list, tuple)):
                for value in node:
                    collect(value)

        collect(program)
        while True:
            before = len(self.tainted)
            self.pretaint_walk(program, functions)
            if len(self.tainted) == before:
                return

    def pretaint_walk(self, node, functions):
        if isinstance(node, (list, tuple)):
            for value in node:
                self.pretaint_walk(value, functions)
            return
        if not isinstance(node, dict):
            return
        k = node.get("k")
        if k == "var":
            for pattern, init in node["decls"]:
                self.taint(pattern_names(pattern), init)
        elif k == "assign":
            self.taint([path_root(node["target"])], node["value"])
        elif k == "forof":
            self.taint(pattern_names(node["pattern"]), node["iter"])
        elif k in ("fundecl", "arrow", "fnexpr"):
            # A function whose body holds another agent's output gives it to its caller.
            body = node["body"]
            if self.refs_taint(body) and k == "fundecl":
                self.tainted.add(node["name"])
        elif k == "call":
            callee, args = node["callee"], node["args"]
            if callee["k"] == "member":
                receiver = callee["obj"]
                if callee["name"] == "push":
                    for arg in args:
                        self.taint([path_root(receiver)], arg)
                if callee["name"] == "then" or self.refs_taint(receiver):
                    for arg in args:
                        if arg["k"] in ("arrow", "fnexpr"):
                            self.tainted.update(pattern_names_list(arg["params"]))
            elif callee["k"] == "id" and callee["name"] in functions:
                for params in functions[callee["name"]]:
                    for param, arg in zip(params, args):
                        self.taint(pattern_names(param), arg)
            elif callee["k"] == "id" and callee["name"] == "pipeline":
                # Every stage after the first reads the one before it.
                for stage in args[2:]:
                    if stage["k"] in ("arrow", "fnexpr") and stage["params"]:
                        self.tainted.update(pattern_names(stage["params"][0]))
                    elif stage["k"] == "id" and stage["name"] in functions:
                        for params in functions[stage["name"]]:
                            if params:
                                self.tainted.update(pattern_names(params[0]))
        if k == "var":
            for pattern, init in node["decls"]:
                if pattern[0] == "id" and init is not None and init["k"] in ("arrow", "fnexpr") and \
                        self.refs_taint(init["body"]):
                    self.tainted.add(pattern[1])
        for value in node.values():
            self.pretaint_walk(value, functions)

    def taint(self, names, source):
        if source is not None and self.refs_taint(source):
            self.tainted.update(n for n in names if n)

    def literal_text(self, node):
        """The text a prompt expression holds literally; what the script computes at run time is not known."""
        if node is None:
            return ""
        k = node["k"]
        if k == "str":
            return node["value"]
        if k == "tmpl":
            return " ".join(part[1] if part[0] == "s" else self.literal_text(part[1]) for part in node["parts"])
        if k == "bin" and node["op"] == "+":
            return self.literal_text(node["l"]) + " " + self.literal_text(node["r"])
        if k == "id":
            return self.literals.get(node["name"], "")
        return ""

    def outside_paths(self, text):
        found = []
        for match in ABS_PATH_RE.finditer(text):
            segments = match.group(1).split("/")
            full = "/" + match.group(1)
            if len(segments) < 2 and segments[0] not in ROOT_DIRS:
                continue
            repository = (self.repository or "").rstrip("/")
            if repository and (full == repository or full.startswith(repository + "/")):
                continue
            found.append(full)
        return found or HOME_RE.findall(text) or PARENT_RE.findall(text)

    def check_call(self, prompt, info, line):
        """The meaning changes of one agent call that its options and prompt show."""
        system = info["system"]
        text = self.literal_text(prompt) + " " + self.literal_text(system)
        # A call with commands can run them; one without, of either vendor, cannot run a test that writes.
        if SHELL_RE.search(text) and not info["commands"]:
            self.meaning_change("prompt_needs_shell", line)
        if self.outside_paths(text):
            self.meaning_change("path_outside_repository", line)
        # A call writes when it can Edit or Write, or has commands; a Codex call with either runs workspace-write.
        writes = info["commands"] or (info["tools"] is not None and bool(set(info["tools"]) & set(WRITE_TOOLS)))
        if writes:
            if self.refs_taint(prompt) or self.refs_taint(system):
                self.meaning_change("untrusted_input_with_write", line)
            if self.parallel_depth:
                self.meaning_change("parallel_write", line)

    def combine(self, op, left, right):
        if op == "+":
            return f"{self.use('js_add')}({left}, {right})"
        return f"({left} {op} {right})"

    def function_body(self, stmts):
        self.scopes.append(set(declared_names_list(stmts)))
        self.run(stmts)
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
            if node["name"] == "size" and self.is_set_operand(node["obj"]):
                return f"{self.use('js_len')}({self.set_operand(node['obj'])})"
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
            self.problem(operator_name(node["op"]), node["line"])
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
            if any(item["k"] == "spread" for item in node["items"]):
                return self.spread_array(node)
            return self.sized_items(node["items"])
        if k == "object":
            return self.object(node)
        if k == "typeof":
            return f"{self.use('js_typeof')}({self.expr(node['e'])})"
        if k in ("assign", "update"):
            self.problem("assignment_in_expression", node["line"])
            return "nil"
        return "nil"

    def sized_items(self, items):
        """A Lua table of the items. When an item may be nil, the table is sized with `js_sized`, because Lua has no
        length for a table with a hole at the front and `js_is_array` would take it for an object."""
        text = "{" + ", ".join(self.expr(item) for item in items) + "}"
        if all(item["k"] in NEVER_NIL_KINDS for item in items):
            return text
        self.use("js_sized")
        return f"js_sized({text}, {len(items)})"

    def identifier(self, node):
        name = node["name"]
        if self.lookup(name):
            if self.is_set(name):
                self.problem("set_used_as_value", node["line"])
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
        self.problem(operator_name(op), node["line"])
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
        if self.is_set_new(node):
            # A Set is a value only where `is_set_operand` reads it: a spread, a for-of, `.size`, `.has`, `.add`
            self.problem("set_used_as_value", node["line"])
            self.drain(node["args"])
            return "nil"
        self.problem("new_expression", node["line"])
        return "nil"

    # Set: a de-duplicated array of strings, numbers and booleans, in insertion order
    def is_set_new(self, node):
        return (node["k"] == "new" and node["callee"]["k"] == "id" and node["callee"]["name"] == "Set"
                and not self.lookup("Set") and len(node["args"]) <= 1)

    def set_scope(self, name):
        return next((scope for scope in reversed(self.scopes) if name in scope), None)

    def bind_set(self, name):
        scope = self.set_scope(name)
        if scope is not None:
            self.set_names.append((scope, name))

    def is_set(self, name):
        scope = self.set_scope(name)
        return scope is not None and any(s is scope and n == name for s, n in self.set_names)

    def is_set_operand(self, node):
        return (node["k"] == "id" and self.is_set(node["name"])) or self.is_set_new(node)

    def set_operand(self, node):
        if node["k"] == "id":
            return lua_name(node["name"])
        return self.set_new(node)

    def maybe_non_primitive(self, node):
        """Whether a Set's source is known to hold something other than strings, numbers and booleans: an array
        literal with an object, array or function in it, or a `map` whose callback returns one. Any other source is
        checked when the run has its values."""
        k = node["k"]
        if k == "array":
            return any(item["k"] in NON_PRIMITIVE_KINDS for item in node["items"])
        if k == "call" and node["callee"]["k"] == "member":
            method, obj = node["callee"]["name"], node["callee"]["obj"]
            if method == "map" and node["args"] and node["args"][0]["k"] == "arrow" \
                    and node["args"][0]["kind"] == "expr":
                return node["args"][0]["body"]["k"] in NON_PRIMITIVE_KINDS
            if method in ("filter", "slice", "sort", "concat"):
                return self.maybe_non_primitive(obj)
        return False

    def set_new(self, node):
        args = node["args"]
        if not args:
            return f"{self.use('js_set_new')}()"
        source = args[0]
        if self.is_set_operand(source):
            return f"{self.use('js_set_new')}({self.set_operand(source)})"
        if self.maybe_non_primitive(source):
            self.problem("set_of_non_primitive", node["line"])
            return "nil"
        return f"{self.use('js_set_new')}({self.expr(source)})"

    def spread_array(self, node):
        """`[a, ...b, c]` as the parts of `js_spread`: a run of items, or one array to spread."""
        parts = []
        run = []
        for item in node["items"]:
            if item["k"] == "spread":
                if run:
                    parts.append("{run = " + self.sized_items(run) + "}")
                    run = []
                source = item["e"]
                text = self.set_operand(source) if self.is_set_operand(source) else self.expr(source)
                parts.append("{spread = " + text + "}")
            else:
                run.append(item)
        if run:
            parts.append("{run = " + self.sized_items(run) + "}")
        return f"{self.use('js_spread')}({{{', '.join(parts)}}})"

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
                return self.agent_call(args, line, node)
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
                if obj["name"] == "JSON" and method == "stringify" and 1 <= len(args) <= 3:
                    return self.stringify(args, line)
                if obj["name"] == "Object" and method in ("keys", "entries") and len(args) == 1:
                    self.meaning_change("key_order", line)
                    return f"{self.use('js_' + method)}({self.expr(args[0])})"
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

    def stringify(self, args, line):
        """`JSON.stringify(x)` and `JSON.stringify(x, null, indent)`: one walker writes both, reading each array's
        length, so a missing item is `null` and never ends an array early; the scalars and the keys are the encoder's
        text, not JavaScript's. A replacer function or list is not translated."""
        if len(args) > 1 and args[1]["k"] != "null":
            self.problem("json_replacer", line)
            self.drain(args)
            return "nil"
        self.meaning_change("json_format", line)
        if len(args) == 3:
            return f"{self.use('js_stringify')}({self.expr(args[0])}, {self.expr(args[2])})"
        return f"{self.use('js_stringify')}({self.expr(args[0])})"

    def method_call(self, obj, method, args, line):
        if self.is_set_operand(obj):
            return self.set_method(obj, method, args, line)
        if method == "sort" and not args:
            if not ascii_literal_list(obj):
                self.meaning_change("string_order", line)
            return f"{self.use('js_sort')}({self.expr(obj)})"
        if method in JS_METHODS and len(args) == 1:
            callback = args[0]
            if callback["k"] == "id" and callback["name"] == "Boolean" and method == "filter":
                fn = self.use("js_truthy")
            else:
                if callback["k"] == "arrow" and self.refs_taint(obj):
                    self.tainted.update(pattern_names_list(callback["params"]))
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
            self.taint([path_root(obj)], args[0])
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

    def set_method(self, obj, method, args, line):
        target = self.set_operand(obj)
        if method == "has" and len(args) == 1:
            return f"{self.use('js_includes')}({target}, {self.expr(args[0])})"
        if method == "add" and len(args) == 1:
            return f"{self.use('js_set_add')}({target}, {self.expr(args[0])})"
        self.problem(f"set_method:{method}", line)
        self.drain(args)
        return "nil"

    def drain(self, nodes):
        """Translates nodes only for the problems they hold, when the call around them is unsupported."""
        for node in nodes:
            self.expr(node)

    def agent_call(self, args, line, node=None):
        if not args or len(args) > 2:
            self.problem("agent_arity", line)
            return "nil"
        if id(node) not in self.claimed:
            self.meaning_change("unchecked_agent_result", line)
        prompt = self.expr(args[0])
        options, info = self.options(args[1] if len(args) > 1 else None, line, args[0])
        self.check_call(args[0], info, line)
        self.agent_calls += 1
        return f"wf.agent({prompt}, {options})"

    def agent_parts(self, call):
        args = call["args"]
        if not args or len(args) > 2:
            self.problem("agent_arity", call["line"])
            return "nil", "nil"
        prompt = self.expr(args[0])
        options, info = self.options(args[1] if len(args) > 1 else None, call["line"], args[0])
        self.check_call(args[0], info, call["line"])
        self.agent_calls += 1
        return prompt, options

    def options(self, node, line, prompt=None):
        """The call's options as a table, the limits they need from the grant, and what the checks read of them.
        `prompt` is the call's prompt expression: a call that names no tools and carries another agent's output in its
        prompt or `system` keeps the read-only set."""
        values = {}
        info = {"tools": None, "system": None, "commands": False, "implicit": False}
        if node is not None:
            if node["k"] != "object" or any(p[0] != "prop" for p in node["props"]):
                self.problem("dynamic_options", line)
                return "nil", info
            for prop in node["props"]:
                key = prop[1]
                if key in ("agentType", "isolation"):
                    self.problem("unsupported_option:" + key, prop[3])
                elif key not in AGENT_OPTION_KEYS:
                    self.problem("agent_option:" + key, prop[3])
                values[key] = prop[2]
        tainted = self.refs_taint(prompt) or self.refs_taint(values.get("system"))
        info["tools"], info["commands"], info["implicit"] = self.record_grant(values, line, tainted)
        info["system"] = values.get("system")
        props = list(node["props"]) if node is not None else []
        if info["implicit"]:
            # The default is written into the call, so the library's own default never stands in for it.
            items = [{"k": "str", "value": tool, "line": line} for tool in info["tools"]]
            props.append(("prop", "tools", {"k": "array", "items": items, "line": line}, line))
            if info["commands"]:
                props.append(("prop", "commands", {"k": "bool", "value": True, "line": line}, line))
        elif info["commands"]:
            # `Bash` is not a tool of the host: the call runs commands under the grant's prefixes instead.
            props = [prop for prop in props if prop[1] != "tools"]
            kept = [tool for tool in info["tools"] if tool != "Bash"]
            if kept:
                items = [{"k": "str", "value": tool, "line": line} for tool in kept]
                props.append(("prop", "tools", {"k": "array", "items": items, "line": line}, line))
            props.append(("prop", "commands", {"k": "bool", "value": True, "line": line}, line))
        # A call the script leaves to the session's model or effort gets the operator's choice, in the call itself, so
        # the library's own default never stands in for it; so does the vendor, when the operator names one.
        for key, value in (("vendor", self.default_vendor), ("model", self.default_model),
                           ("effort", self.default_effort)):
            if key not in values and value is not None:
                props.append(("prop", key, {"k": "str", "value": value, "line": line}, line))
        if not props:
            return "nil", info
        return self.expr({"k": "object", "props": props, "line": line}), info

    def record_vendor(self, values, line):
        """The call's vendor: its literal `vendor` option, else `--default-vendor`, else Claude.
        Returns None when the option is not one the translator can carry."""
        node = values.get("vendor")
        if node is None:
            vendor = self.default_vendor or "claude"
        elif node["k"] != "str":
            self.problem("dynamic_option:vendor", line)
            return None
        elif node["value"] not in VENDORS:
            self.problem("invalid_option_value:vendor", line)
            return None
        else:
            vendor = node["value"]
        self.vendors.add(vendor)
        if vendor == "codex":
            # The script would have run the call on Claude Code, and the original cannot be run on Codex to compare.
            self.meaning_change("vendor:codex", line)
        return vendor

    def record_grant(self, values, line, tainted=False):
        """Adds the call's literal options to the grant and records what they leave to the session. Returns the call's
        tools (its literal list, or the default of a call that names none, or None), whether the call runs commands,
        and whether its tools are the default."""
        vendor = self.record_vendor(values, line) or "claude"
        self.record_choice(values, "model", self.default_model, self.models.setdefault(vendor, set()),
                           lambda v: MODEL_RE.match(v), line)
        self.record_choice(values, "effort", self.default_effort, self.efforts.setdefault(vendor, set()),
                           lambda v: v in EFFORTS, line)
        tools = values.get("tools")
        listed = None
        commands = False
        implicit = tools is None
        if implicit and tainted:
            # Another agent's output is untrusted text: a call that reads it gets no write and no command.
            listed = list(DEFAULT_TOOLS)
            self.tools.update(listed)
            self.meaning_change("implicit_tools_tainted", line)
        elif implicit:
            # Claude Code gives such an agent every tool; the host's grant goes as far as edits in the worktree and the
            # operator's command prefixes, and never to an MCP server.
            listed = list(IMPLICIT_TOOLS)
            self.tools.update(listed)
            self.meaning_change("implicit_tools", line)
            if self.command_prefixes:
                commands = True
                self.commands.add(vendor)
            if vendor == "codex":
                # A Codex call that can Edit or Write runs workspace-write, which needs `commands.codex`.
                self.commands.add("codex")
        elif tools["k"] == "array" and all(item["k"] == "str" for item in tools["items"]):
            listed = [item["value"] for item in tools["items"]]
            for tool in listed:
                if tool in ALLOWED_TOOLS:
                    self.tools.add(tool)
                elif tool == "Bash" and self.command_prefixes:
                    commands = True
                else:
                    self.problem("unsupported_tool:" + tool, line)
            if commands:
                # Claude runs the granted prefixes; Codex cannot be held to them and runs any command its
                # workspace-write sandbox allows.
                self.commands.add(vendor)
                self.meaning_change("commands_prefixes", line)
                if not [tool for tool in listed if tool != "Bash"]:
                    self.tools.update(DEFAULT_TOOLS)
            if vendor == "codex" and set(listed) & set(WRITE_TOOLS):
                # A Codex call that can Edit or Write runs workspace-write, which needs `commands.codex`.
                self.commands.add("codex")
        else:
            self.problem("dynamic_option:tools", line)
        if vendor == "codex":
            if "max_budget_usd" in values:
                self.problem("invalid_option_value:max_budget_usd", line)
        else:
            self.record_number(values, "max_budget_usd", DEFAULT_BUDGET_USD, self.budgets, float, line)
        self.record_number(values, "deadline_ms", DEFAULT_DEADLINE_MS, self.deadlines, lambda t: int(float(t)), line)
        return listed, commands, implicit

    def record_choice(self, values, key, default, grant, valid, line):
        node = values.get(key)
        if node is None:
            if default is None:
                self.problem("implicit_" + key, line)
            else:
                grant.add(default)
                self.meaning_change(f"default_{key}:{default}", line)
        elif node["k"] == "str":
            if valid(node["value"]):
                grant.add(node["value"])
            else:
                self.problem("invalid_option_value:" + key, line)
        else:
            self.problem("dynamic_option:" + key, line)

    def record_number(self, values, key, default, bounds, convert, line):
        node = values.get(key)
        if node is None:
            bounds.append(default)
        elif node["k"] == "num":
            try:
                bounds.append(convert(node["text"].replace("_", "")))
            except (ValueError, OverflowError):
                self.problem("dynamic_option:" + key, line)
        else:
            self.problem("dynamic_option:" + key, line)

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
        self.parallel_depth += 1
        try:
            thunks = self.thunk_list(args[0], line)
        finally:
            self.parallel_depth -= 1
        return f"{self.use('js_parallel')}({thunks}, {opts})"

    def thunk_list(self, node, line):
        if node["k"] == "array":
            return "{" + ", ".join(self.thunk_item(item) for item in node["items"]) + "}"
        if node["k"] == "call" and node["callee"]["k"] == "member" and node["callee"]["name"] == "map" \
                and len(node["args"]) == 1 and node["args"][0]["k"] == "arrow" \
                and node["args"][0]["kind"] == "expr":
            arrow = node["args"][0]
            if self.refs_taint(node["callee"]["obj"]):
                self.tainted.update(pattern_names_list(arrow["params"]))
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
                self.tainted.update(pattern_names_list(post["params"]))  # the call's result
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


def pattern_names_list(patterns):
    return [name for pattern in patterns for name in pattern_names(pattern)]


def path_root(node):
    """The name at the root of `a.b.c` or `a[0]`, or None."""
    while node["k"] in ("member", "index"):
        node = node["obj"]
    return node["name"] if node["k"] == "id" else None


def is_id(node, name):
    return isinstance(node, dict) and node.get("k") == "id" and node["name"] == name


def is_check_node(node, name):
    """Whether this node itself checks `name`: as a test, under `!`, as the left side of `&&`, `||` or `??`, or against
    null."""
    k = node.get("k")
    if k in ("if", "cond", "while") and is_id(node["test"], name):
        return True
    if k == "unary" and node["op"] == "!" and is_id(node["e"], name):
        return True
    if k == "bin":
        if node["op"] in ("&&", "||", "??") and is_id(node["l"], name):
            return True
        if node["op"] in ("===", "!==") and ((is_id(node["l"], name) and node["r"]["k"] == "null") or
                                              (is_id(node["r"], name) and node["l"]["k"] == "null")):
            return True
    return False


def first_use_of(node, name):
    """The first use of `name` in the tree, in source order: "check" when a check form tests it, "read" for any other
    mention, None when it is not mentioned."""
    if isinstance(node, (list, tuple)):
        for v in node:
            found = first_use_of(v, name)
            if found:
                return found
        return None
    if not isinstance(node, dict):
        return None
    if is_check_node(node, name):
        return "check"
    if node.get("k") == "id" and node["name"] == name:
        return "read"
    for v in node.values():
        found = first_use_of(v, name)
        if found:
            return found
    return None


def mentions_name(node, name):
    """Whether the tree has an identifier called `name`."""
    if isinstance(node, dict):
        if node.get("k") == "id" and node["name"] == name:
            return True
        return any(mentions_name(v, name) for v in node.values())
    if isinstance(node, (list, tuple)):
        return any(mentions_name(v, name) for v in node)
    return False


def contains_call_of(node, names):
    """Whether the tree calls one of the named functions."""
    if isinstance(node, dict):
        if node.get("k") == "call" and node["callee"]["k"] == "id" and node["callee"]["name"] in names:
            return True
        return any(contains_call_of(v, names) for v in node.values())
    if isinstance(node, (list, tuple)):
        return any(contains_call_of(v, names) for v in node)
    return False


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


def ascii_literal_list(node):
    """An array literal of strings and numbers that are all ASCII: its default sort is by code unit."""
    if node["k"] != "array" or any(item["k"] not in ("str", "num") for item in node["items"]):
        return False
    return all(item["k"] == "num" or item["value"].isascii() for item in node["items"])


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
        problem("number:" + text, line)
        return "nil"


# --- Assembly -----------------------------------------------------------------------------------------------------------

def named(items):
    """A `(construct, line)` list with safe names, without repeats."""
    return list(dict.fromkeys((safe_name(construct), line) for construct, line in items))


def header_lines(meta, meaning):
    description = header_text(meta.get("description") or "")
    lines = [
        "-- Generated by plugins/centurion/skills/author-workflow/translate/js2lua.py from a Claude Code",
        f"-- workflow script{': ' + description if description else ''}.",
        "-- Do not edit by hand: change the script and translate it again.",
        "-- Install centurion-agent-call@2 (library/agent-call) beside this bundle when it calls parallel.",
    ]
    names = list(dict.fromkeys(name for name, _ in meaning))
    if names:
        lines.append("-- Meaning changes from the script (read before install), names only:")
        row = "--"
        for name in names:
            if len(row) + len(name) + 2 > 118 and row != "--":
                lines.append(row)
                row = "--"
            row += (" " if row == "--" else ", ") + name
        lines.append(row)
    return lines


def translate(src: str, name: str | None, version: int, repository: str | None, default_model: str | None = None,
              default_effort: str | None = None, strict: bool = False, default_vendor: str | None = None,
              command_prefixes: list | None = None):
    """Translate a script. Returns a dict: `problems` (construct, line), `meaning_changes` (name, line), and `files`
    (name to text) when there are no problems. With `strict`, a meaning change blocks like a problem.
    `default_vendor` is the vendor of a call that names none (Claude without it); `command_prefixes`, a list of argv
    prefixes, turns a call's `Bash` tool into commands under the grant."""
    problems: list = []
    try:
        program = parse(src, problems)
    except ParseError as error:
        return {"ok": False, "error": f"cannot read the script: {error} (line {error.line})", "problems": named(problems),
                "meaning_changes": []}
    except (ValueError, IndexError, RecursionError) as error:
        return {"ok": False, "error": f"cannot read the script: {type(error).__name__}", "problems": named(problems),
                "meaning_changes": []}
    translator = Translator(problems, repository, default_model, default_effort, default_vendor, command_prefixes)
    body = translator.program(program)
    translator.report_unreached_tries(program)
    meta = translator.meta or {}
    bundle_name = name or meta.get("name")
    if bundle_name and not BUNDLE_NAME_RE.match(bundle_name):
        problems.append(("invalid_bundle_name", 0))
    meaning = named(translator.meaning)
    if problems:
        return {"ok": False, "error": None, "problems": named(problems), "meaning_changes": meaning,
                "agent_calls": translator.agent_calls, "parallel_calls": translator.parallel_calls}
    if not bundle_name:
        return {"ok": False, "error": "the script has no meta.name: pass --name", "problems": [],
                "meaning_changes": meaning}
    if strict and meaning:
        return {"ok": False, "error": None, "problems": [], "meaning_changes": meaning, "blocked_by_strict": True,
                "agent_calls": translator.agent_calls, "parallel_calls": translator.parallel_calls}

    header = header_lines(meta, meaning) + ["local wf = require(\"centurion.workflow\")"]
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
            return {"ok": False, "error": "the script calls agent or parallel: pass --repository", "problems": [],
                    "meaning_changes": meaning}
        # agent.run's version 2 limits: each vendor used, with its models and efforts, and a
        # budget only when Claude is used.
        vendors = [vendor for vendor in VENDORS if vendor in translator.vendors]
        limits = {
            "repository": repository,
            "vendors": vendors,
            "models": {vendor: sorted(translator.models[vendor]) for vendor in vendors},
            "efforts": {vendor: sorted(translator.efforts[vendor]) for vendor in vendors},
        }
        if "claude" in translator.vendors:
            limits["max_budget_usd"] = max(translator.budgets)
        limits["max_deadline_ms"] = max(translator.deadlines)
        limits["tools"] = sorted(translator.tools)
        commands = {}
        if "claude" in translator.commands:
            commands["claude"] = {"prefixes": [list(prefix) for prefix in command_prefixes]}
        if "codex" in translator.commands:
            commands["codex"] = {"any_in_sandbox": True}
        if commands:
            limits["commands"] = commands
        manifest["grants"] = [{"capability": "agent.run", "limits": limits}]
    return {
        "ok": True,
        "name": bundle_name,
        "problems": [],
        "meaning_changes": meaning,
        "files": {"bundle.json": json.dumps(manifest, indent=2) + "\n", "main.lua": main_text},
        "agent_calls": translator.agent_calls,
        "parallel_calls": translator.parallel_calls,
    }


def option_error(args) -> str | None:
    """The first invalid command-line value, as a message, or None."""
    if args.default_model is not None and not MODEL_RE.match(args.default_model):
        return "--default-model must be 1 to 64 characters of A-Z, a-z, 0-9, '.', '_' and '-'"
    if args.default_effort is not None and args.default_effort not in EFFORTS:
        return "--default-effort must be one of " + ", ".join(EFFORTS)
    if args.default_vendor is not None and args.default_vendor not in VENDORS:
        return "--default-vendor must be one of " + ", ".join(VENDORS)
    prefixes = command_prefixes(args.command_prefix)
    if prefixes is None:
        return (f"--command-prefix must be 1 to {MAX_COMMAND_PREFIXES} prefixes of 1 to {MAX_COMMAND_TOKENS} words, "
                "each 1 to 128 characters of A-Z, a-z, 0-9 and ._/=:@+-")
    if args.version < 1:
        return "--version must be 1 or more"
    return None


def command_prefixes(values):
    """The `--command-prefix` values as argv prefixes, without repeats and in their order, or None when one is invalid:
    a word is a token, so no shell metacharacter, glob or quoting reaches the grant."""
    prefixes = []
    for value in values or []:
        tokens = value.split()
        if not 1 <= len(tokens) <= MAX_COMMAND_TOKENS or not all(COMMAND_TOKEN_RE.match(t) for t in tokens):
            return None
        if tokens not in prefixes:
            prefixes.append(tokens)
    if len(prefixes) > MAX_COMMAND_PREFIXES:
        return None
    return prefixes


# The repository a catalogue run names when the operator gives none: the bundles go to a temporary directory and are
# never installed, so the path only has to pass the translator's own checks.
CATALOGUE_REPOSITORY = "/catalogue/repository"


def catalogue_scripts(directory: Path):
    """The `.js` files under `directory`, at any depth, sorted by their path relative to it, so a second run lists them
    in the same order."""
    found = [path for path in directory.rglob("*.js") if path.is_file()]
    return sorted(found, key=lambda path: path.relative_to(directory).as_posix())


def catalogue(directory: Path, options: dict, out_root: Path):
    """Translates every script under `directory` into its own folder of `out_root`, and returns the report: one entry per
    script (`translated`, `unsupported` or `error`, with its construct and meaning-change names) and the totals per
    construct and per meaning change, each as entries and files. Nothing is installed or run."""
    files = []
    constructs: dict = {}
    meanings: dict = {}

    def count(table, names):
        for name in names:
            entry = table.setdefault(name, {"entries": 0, "files": 0})
            entry["entries"] += 1
        for name in dict.fromkeys(names):
            table[name]["files"] += 1

    for index, path in enumerate(catalogue_scripts(directory)):
        relative = path.relative_to(directory).as_posix()
        try:
            src = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as error:
            files.append({"script": relative, "status": "error", "error": "cannot read the file: " + type(error).__name__,
                          "unsupported": [], "meaning_changes": []})
            continue
        result = translate(src, options.get("name"), 1, options["repository"], options.get("default_model"),
                           options.get("default_effort"), False, options.get("default_vendor"),
                           options.get("command_prefixes"))
        problems = [name for name, _ in result.get("problems", [])]
        meaning = [name for name, _ in result.get("meaning_changes", [])]
        if result["ok"]:
            status = "translated"
            write_bundle(result, out_root / f"{index:03d}")
        elif problems:
            status = "unsupported"
        else:
            status = "error"
        count(constructs, problems)
        count(meanings, meaning)
        entry = {"script": relative, "status": status, "unsupported": sorted(dict.fromkeys(problems)),
                 "meaning_changes": sorted(dict.fromkeys(meaning))}
        if status == "error":
            entry["error"] = header_text(result.get("error") or "")
        files.append(entry)

    def ordered(table):
        return [{"name": name, **table[name]}
                for name in sorted(table, key=lambda name: (-table[name]["files"], -table[name]["entries"], name))]

    statuses = [entry["status"] for entry in files]
    return {
        "directory": str(directory),
        "files": files,
        "totals": {"files": len(files), "translated": statuses.count("translated"),
                   "unsupported": statuses.count("unsupported"), "error": statuses.count("error")},
        "constructs": ordered(constructs),
        "meaning_changes": ordered(meanings),
    }


def print_catalogue(report):
    for entry in report["files"]:
        if entry["status"] == "translated":
            print(f"{entry['script']}: translated")
        elif entry["status"] == "unsupported":
            print(f"{entry['script']}: unsupported: {', '.join(entry['unsupported'])}")
        else:
            print(f"{entry['script']}: error: {entry['error']}")
    totals = report["totals"]
    print(f"total: {totals['files']} files, {totals['translated']} translated, {totals['unsupported']} unsupported, "
          f"{totals['error']} with an error")
    for item in report["constructs"]:
        print(f"construct {item['name']}: {item['entries']} entries in {item['files']} files")
    for item in report["meaning_changes"]:
        print(f"meaning change {item['name']}: {item['entries']} entries in {item['files']} files")


def write_bundle(result, out: Path):
    """Writes a translation's files under `out`: `bundle.json` and `main.lua`, and each child bundle in its own folder
    under `children/`."""
    out.mkdir(parents=True, exist_ok=True)
    for filename, text in result["files"].items():
        target = out / filename
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description="Translate a Claude Code workflow script into a Centurion bundle.")
    parser.add_argument("script", type=Path, nargs="?")
    parser.add_argument("--catalogue", type=Path, metavar="DIR",
                        help="translate every .js script under DIR into a temporary directory and print, per script, "
                             "translated or its unsupported constructs, and the totals per construct; installs nothing")
    parser.add_argument("--out", type=Path, help="bundle directory to write (only when nothing is unsupported)")
    parser.add_argument("--name", help="bundle name (default: meta.name)")
    parser.add_argument("--version", type=int, default=1)
    parser.add_argument("--repository", help="absolute path of the repository the agent grant names")
    parser.add_argument("--default-model", help="the model for a call that names none (recorded as default_model:M)")
    parser.add_argument("--default-effort", help="the effort for a call that names none (recorded as default_effort:E)")
    parser.add_argument("--default-vendor", help="the vendor for a call that names none, claude (the default) or codex "
                                                 "(each Codex call is recorded as vendor:codex)")
    parser.add_argument("--command-prefix", action="append", metavar="PREFIX",
                        help="a command a call with the Bash tool may run, as words (\"make test\"); repeatable. "
                             "Bash becomes commands under the grant (recorded as commands_prefixes)")
    parser.add_argument("--strict", action="store_true", help="a meaning change blocks the bundle like an unsupported construct")
    parser.add_argument("--json", action="store_true", help="print the report as JSON")
    args = parser.parse_args(argv)

    message = option_error(args)
    if message is not None:
        print(f"error: {message}")
        return 1
    if args.catalogue is not None:
        return main_catalogue(args)
    if args.script is None:
        print("error: name a script, or a directory with --catalogue")
        return 1
    try:
        src = args.script.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as error:
        print(f"error: cannot read {args.script}: {type(error).__name__}")
        return 1
    result = translate(src, args.name, args.version, args.repository, args.default_model, args.default_effort,
                       args.strict, args.default_vendor, command_prefixes(args.command_prefix))
    problems = [{"construct": c, "line": l} for c, l in result.get("problems", [])]
    meaning = [{"construct": c, "line": l} for c, l in result.get("meaning_changes", [])]
    blocked = bool(result.get("blocked_by_strict"))
    report = {"script": str(args.script), "ok": result["ok"], "error": result.get("error"),
              "unsupported": problems, "meaning_changes": meaning, "blocked_by_strict": blocked, "bundle": None,
              "agent_calls": result.get("agent_calls", 0), "parallel_calls": result.get("parallel_calls", 0)}
    if result["ok"] and args.out is not None:
        write_bundle(result, args.out)
        report["bundle"] = str(args.out)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        if result.get("error"):
            print(f"error: {result['error']}")
        for item in problems:
            print(f"unsupported: {item['construct']}" + (f" (line {item['line']})" if item["line"] else ""))
        for item in meaning:
            label = "meaning change (blocks under --strict)" if blocked else "meaning change"
            print(f"{label}: {item['construct']}" + (f" (line {item['line']})" if item["line"] else ""))
        if result["ok"]:
            print(f"translated {args.script.name} as {result['name']}" +
                  (f" into {report['bundle']}" if report["bundle"] else ""))
    if result.get("error") and not problems:
        return 1
    if problems or blocked:
        return 2
    return 0


def main_catalogue(args):
    """`--catalogue DIR`: exit 0 when every script was read and translated or listed, 1 when DIR is not a directory or
    a script was named too."""
    if args.script is not None or args.out is not None or args.name is not None:
        print("error: --catalogue takes no script, --out or --name")
        return 1
    if not args.catalogue.is_dir():
        print(f"error: {args.catalogue} is not a directory")
        return 1
    options = {"repository": args.repository or CATALOGUE_REPOSITORY, "default_model": args.default_model,
               "default_effort": args.default_effort, "default_vendor": args.default_vendor,
               "command_prefixes": command_prefixes(args.command_prefix)}
    with tempfile.TemporaryDirectory(prefix="js2lua-catalogue-") as out_root:
        report = catalogue(args.catalogue, options, Path(out_root))
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print_catalogue(report)
    return 0


if __name__ == "__main__":
    sys.exit(main())
