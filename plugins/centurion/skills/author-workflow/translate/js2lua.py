#!/usr/bin/env python3
"""Translate a Claude Code dynamic workflow script into a Centurion bundle.

    js2lua.py SCRIPT.js --out DIR --repository ABSOLUTE_PATH [--name NAME] [--version N] [--json]
                [--default-model MODEL] [--default-effort EFFORT] [--default-vendor claude|codex]
                [--allow-model VENDOR=MODEL ...] [--command-prefix "make test" ...] [--strict]
    js2lua.py --catalogue DIR [--default-model MODEL] [--default-effort EFFORT] [--repository PATH] [--json] ...

The script is JavaScript in the form Claude Code's workflow runner reads: `export const meta`, a body that calls
`agent()`, `parallel()`, `pipeline()`, `phase()`, `log()` and reads `args`. The output is a bundle directory (bundle.json
and main.lua) that requires `centurion.workflow` and needs `centurion-agent-call@5` installed beside it. A `parallel` over
a top-level helper and a `pipeline` run one child run per item, of child bundles written beside the bundle, in
`<out>.children/`. The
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
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

# --- Errors -------------------------------------------------------------------------------------------------------------


class ParseError(Exception):
    def __init__(self, message: str, line: int):
        super().__init__(message)
        self.line = line


# The version of this translator's output form, written in each main.lua header beside the script's SHA-256: a bundle
# says which script, read by which translator, made it. Raise it when the text a script translates to changes.
TRANSLATOR_VERSION = 1
# A schema's greatest size once minified: the host refuses a larger one for either vendor.
MAX_SCHEMA_BYTES = 16384
# The keywords of the strict subset of JSON Schema that Codex accepts, as the host's `strict_schema_violation` has them.
STRICT_KEYWORDS = ("type", "properties", "required", "additionalProperties", "items", "enum", "const", "anyOf",
                   "description", "$defs", "$ref")
# The most versions the install walk of `--run` tries before it gives up.
MAX_VERSION_TRIES = 1000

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
                     "phase", "isolation"}
# The options that decide what a call may do or spend: when the options are built in a variable, each of these must
# resolve to a literal at translate time. The others (`label`, `phase`, `schema`) only shape the output or the display
# and may be computed when the script runs.
STATIC_OPTION_KEYS = ("vendor", "model", "effort", "tools", "system", "max_budget_usd", "deadline_ms", "isolation",
                      "agentType")
# How many isolated worktrees one run may make, when the script asks for any: the grant's `isolated_worktrees`.
DEFAULT_ISOLATED_WORKTREES = 16
MAX_ISOLATED_WORKTREES = 64
# The most directories `--read-dir` may name: the grant's `read_dirs` bound.
MAX_READ_DIRS = 8
# The library's defaults: a call that names none of these uses them, so the grant must allow them.
DEFAULT_MODEL = "haiku"
DEFAULT_EFFORT = "low"
DEFAULT_BUDGET_USD = 1
DEFAULT_DEADLINE_MS = 600000
# A translated call that names no cap gets the run cost ceiling as its budget, at most the grant's greatest, and the
# grant's greatest deadline, 25 minutes: Claude Code bounds a call by neither, so the run's own bounds stand in.
MAX_CALL_BUDGET_USD = 20
CALL_DEADLINE_MS = 1500000
# The run cost ceiling a translated bundle enforces when the operator names none, in USD, and the largest one allowed.
DEFAULT_MAX_RUN_USD = 5
MAX_RUN_USD_LIMIT = 10000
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
# The tool folders every Codex call's permission profile can read besides its worktree (the host's list, `codex_tool_directories`
# in src/capabilities/agent_contract.cppm), so a call can run git, a compiler and make; shown with the grant before a run.
CODEX_TOOL_DIRECTORIES = ("/usr", "/opt/homebrew", "/usr/local", "/Library/Developer/CommandLineTools")
# A command prefix of the Claude commands grant: 1 to 32 prefixes of 1 to 8 tokens, each token 1
# to 128 characters with no shell metacharacter, space or glob.
COMMAND_TOKEN_RE = re.compile(r"^[A-Za-z0-9._/=:@+-]{1,128}$")
MAX_COMMAND_PREFIXES = 32
MAX_COMMAND_TOKENS = 8
MODEL_RE = re.compile(r"^[A-Za-z0-9._-]{1,64}$")
BUNDLE_NAME_RE = re.compile(r"^[a-z][a-z0-9-]{0,63}$")
UNSAFE_NAME_CHARS = re.compile(r"[^A-Za-z0-9_:.\-]")
# A `schema_not_strict` name ends in a JSON pointer, which also uses `/`, `~` and the `$` of `$defs`.
POINTER_NAME_CHARS = re.compile(r"[^A-Za-z0-9_:.\-/~$]")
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
    characters. Every other character, control characters and non-ASCII text included, becomes `_`. The pointer of a
    `schema_not_strict:` name may also hold `/`, `~` and `$`."""
    text = str(text)
    chars = POINTER_NAME_CHARS if text.startswith("schema_not_strict:") else UNSAFE_NAME_CHARS
    return chars.sub("_", text)[:NAME_LIMIT]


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
            pattern = self.binding(array_ok=True)
            init = self.assignment() if self.eat("=") else None
            decls.append((pattern, init))
            if not self.eat(","):
                break
        return {"k": "var", "kind": kind, "decls": decls, "line": line}

    def binding(self, array_ok=False):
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
            if array_ok:
                return self.array_pattern()
            self.skip_group()
            self.problem("array_destructuring", tok.line)
            return ("bad",)
        self.fail("expected a name")

    def array_pattern(self):
        """`[a, , b]`: plain names and holes, as `("arr", [name or None, ...])`. A rest element, a default and a nested
        pattern are named and refused; the pattern is then `("bad",)`."""
        line = self.expect("[").line
        entries = []
        bad = False
        while not self.at("]"):
            if self.at(","):
                self.next()
                entries.append(None)
                continue
            if self.at("..."):
                self.next()
                self.problem("rest_pattern", line)
                bad = True
                self.binding(array_ok=True)
            elif self.at("[") or self.at("{"):
                self.problem("nested_destructuring", line)
                bad = True
                if self.at("["):
                    self.skip_group()
                else:
                    self.binding()
            else:
                entries.append(self.binding()[1])
            if self.eat("="):
                self.problem("destructuring_default", line)
                self.assignment()
                bad = True
            if not self.eat(","):
                break
        self.expect("]")
        return ("bad",) if bad else ("arr", entries)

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
    "js_try": (["js_str"], """local js_try_depth = 0
local function js_raise(code, message)
  if js_try_depth > 0 then
    error({ js_throw = true, code = code, message = message }, 0)
  end
  return wf.fail(code, message)
end
local function js_raise_value(value, message)
  if js_try_depth > 0 then
    error({ js_throw = true, thrown = true, value = value, code = "script_error", message = message }, 0)
  end
  return wf.fail("script_error", message)
end
local function js_caught(err)
  if type(err) == "table" and err.js_throw then
    if err.thrown then return err.value end
    return { name = "Error", message = js_str(err.message), code = err.code }
  end
  return { name = "TypeError", message = js_str(err) }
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
    "js_cost": ([], """local js_cost = { ceiling = 0, spent = 0 }
local function js_cost_check()
  if js_cost.spent >= js_cost.ceiling then
    wf.fail("run_cost_ceiling", "the run's recorded cost reached its ceiling of " .. tostring(js_cost.ceiling)
      .. " USD: no further agent call starts")
  end
end
local function js_cost_add(usd)
  if type(usd) == "number" then js_cost.spent = js_cost.spent + usd end
end"""),
    "js_agent": (["js_cost"], """local function js_agent(prompt, options)
  js_cost_check()
  local value, reply = wf.agent(prompt, options)
  if reply ~= nil then js_cost_add(reply.cost_usd) end
  return value, reply
end"""),
    "js_parallel": (["js_len", "js_sized", "js_cost"], "local function js_parallel(thunks, opts)\n  local posts = {}\n  local wrapped = {}\n"
                                "  for i = 1, js_len(thunks) do\n    wrapped[i] = function()\n"
                                "      local prompt, options, post = thunks[i]()\n"
                                "      posts[i] = post or false\n      return prompt, options\n    end\n  end\n"
                                "  js_cost_check()\n"
                                "  local library, _, costs = wf.parallel(wrapped, opts)\n"
                                "  js_cost_add(costs.total)\n"
                                "  local results = {}\n"
                                "  for i = 1, library.n do\n"
                                "    results[i] = library[i]\n"
                                "    if posts[i] then results[i] = posts[i](library[i]) end\n  end\n"
                                "  return js_sized(results, library.n)\nend"),
    "js_throw": ([], """local function js_throw(code, message, value, thrown)
  error({ js_throw = true, code = code, message = message, value = value, thrown = thrown }, 0)
end
local function js_caught(err)
  if type(err) == "table" and err.js_throw then
    if err.thrown then return err.value end
    return { name = "Error", message = tostring(err.message), code = err.code }
  end
  return { name = "TypeError", message = tostring(err) }
end"""),
    "js_fanout": (["js_sized", "js_cost"], """local js_fanouts = { fanout = 0, pipeline = 0 }
local function js_fanout(kind, items, opts, input_args)
  js_fanouts[kind] = js_fanouts[kind] + 1
  local group = kind .. "-" .. js_fanouts[kind]
  local n = #items
  if n == 0 then return js_sized({}, 0) end
  local concurrency = 4
  if opts ~= nil and opts.concurrency ~= nil then concurrency = opts.concurrency end
  if math.type(concurrency) ~= "integer" or concurrency < 1 or concurrency > 256 then
    wf.fail("invalid_options", "parallel concurrency must be an integer from 1 to 256")
  end
  js_cost_check()
  -- Each child gets an equal share of what is left and returns what it spent, so the children together stay within
  -- the ceiling, past it only by the calls live when a child reached its share.
  local share = (js_cost.ceiling - js_cost.spent) / n
  local spec = {}
  for i = 1, n do
    local input = { args = input_args, params = items[i].params, item = items[i].item, index = items[i].index,
      cost_left = share }
    spec[i] = { key = "item-" .. i, workflow = items[i].workflow, input = json.encode(input) }
  end
  workflow.children(group, { workflow = items[1].workflow, items = spec, concurrency = concurrency,
    on_failure = "collect_all", grants = { "agent.run" } })
  local results = {}
  for i = 1, n do
    local status, body = workflow.child_result(group, "item-" .. i)
    local ok, reply = pcall(json.decode, body)
    if not ok or type(reply) ~= "table" then reply = {} end
    local label = group .. ".item-" .. i
    if status ~= "completed" and reply.code == "run_cost_ceiling" then
      wf.fail("run_cost_ceiling", label .. " reached its share, " .. tostring(share) .. " USD, of the run's cost ceiling of "
        .. tostring(js_cost.ceiling) .. " USD")
    end
    if status ~= "completed" then
      wf.fail("parallel_child_failed", label .. " ended as " .. tostring(status) .. ": " .. tostring(reply.code)
        .. ": " .. tostring(reply.message))
    end
    js_cost_add(reply.cost_usd)
    wf.add_refusals(label, reply.refusals)
    if type(reply.logs) == "table" then
      for j = 1, #reply.logs do wf.log(label .. ": " .. tostring(reply.logs[j])) end
    end
    if reply.threw then
      wf.log(label .. ": threw " .. tostring(reply.code) .. ": " .. tostring(reply.message))
    else
      results[i] = reply.result
    end
  end
  return js_sized(results, n)
end"""),
    "js_pipeline": (["js_len", "js_fanout"], """local function js_pipeline(list, workflow_ref, input_args)
  local items = {}
  for i = 1, js_len(list) do
    items[i] = { workflow = workflow_ref, item = list[i], index = i - 1 }
  end
  return js_fanout("pipeline", items, nil, input_args)
end"""),
    "js_child_finish": (["js_str", "js_cost"], """local function js_child_finish(ok, value)
  local out = { logs = wf.logs(), cost_usd = js_cost.spent, refusals = wf.refusals() }
  if ok then
    out.result = value
  else
    out.threw = true
    if type(value) == "table" and value.js_throw then
      out.code = value.code
      out.message = js_str(value.message)
    else
      out.code = "stage_threw"
      out.message = js_str(value)
    end
  end
  return workflow.complete(json.encode(out))
end"""),
}
HELPER_ORDER = list(HELPERS)
# The prelude helpers whose `wf.fail` stands for a JavaScript TypeError: in a child run they throw instead, so the item
# is null as a thrown item is in Claude Code.
SCRIPT_CHECK_HELPERS = ("js_spread", "js_flatMap", "js_set_new", "js_set_add", "js_sort", "js_keys")
# The calls whose side effects a child run must not repeat, and the calls that fan out.
EFFECT_CALLS = ("agent", "parallel", "pipeline", "phase", "log")
FAN_OUT_CALLS = ("parallel", "pipeline")
# Array methods whose answer is always a list.
LIST_METHODS = ("map", "filter", "slice", "split", "concat", "flat", "flatMap", "sort", "reverse")
# The bundle a library `parallel` runs each item through: a child bundle may not take its name.
AGENT_CALL_BUNDLE = "centurion-agent-call"

JS_METHODS = {"map": "js_map", "filter": "js_filter", "find": "js_find", "some": "js_some", "every": "js_every",
              "forEach": "js_forEach", "flatMap": "js_flatMap"}
# The values a Set may hold and the node kinds that are never one.
SET_VALUE_KINDS = ("str", "num", "bool", "tmpl")
NEVER_NIL_KINDS = ("str", "num", "bool", "tmpl", "object", "array", "arrow", "fnexpr", "regex")
NON_PRIMITIVE_KINDS = ("object", "array", "arrow", "fnexpr", "new", "regex")


class Translator:
    def __init__(self, problems, repository=None, default_model=None, default_effort=None, default_vendor=None,
                 command_prefixes=None, name=None, version=1, child=False, max_run_usd=DEFAULT_MAX_RUN_USD):
        self.problems = problems
        self.max_run_usd = max_run_usd
        self.isolated_calls = 0  # agent calls with isolation: 'worktree'; any makes the grant version 3
        self.name = name  # --name, or None for meta.name
        self.version = version
        self.child = child  # translating the body of a child run: a fan-out item or a pipeline item
        self.bundle_name = name or "bundle"
        self.top_decls = {}  # top-level name to (kind, node, statement)
        self.top_stmts = []
        self.mutated = set()  # top-level names a statement assigns or changes in place
        self.child_specs = {}  # child bundle name to what it runs
        self.inline_specs = {}  # a parallel item with a body of its own (its node's id) to its child's spec
        self.child_files = {}  # child bundle name to its files, name to text
        self.children = []  # the child bundle names, in the order they were made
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
        # The `try` bodies and handlers being translated in the current function, innermost last: each is a closure, so a
        # `return`, `break` or `continue` in it leaves the closure as a tag the code after the `pcall` acts on.
        self.try_frames = []
        self.raising = False  # the script has a `try`: its checks raise a catchable error inside one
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
        self.script = None  # the whole parsed script, where options built in a variable are resolved
        self.bindings = None  # name to the places that declare it in the whole script

    # bookkeeping
    def problem(self, construct, line):
        self.problems.append((construct, line))

    def meaning_change(self, name, line):
        self.meaning.append((name, line))

    def call_budget(self):
        """The budget of a call that names none: the run cost ceiling, at most the grant's greatest."""
        return min(self.max_run_usd, MAX_CALL_BUDGET_USD)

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
        self.script = stmts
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
        self.bundle_name = self.name or (self.meta or {}).get("name") or "bundle"
        self.record_top(top)
        self.raising = contains_kind(top, "try")
        self.scopes.append(set(names))
        self.top_names = [lua_name(n) for n in names]
        self.pretaint(stmts)
        self.run([s for s in top if s["k"] == "fundecl"] + [s for s in top if s["k"] != "fundecl"], top=True)
        self.emit("return wf.finish(nil)")
        self.scopes.pop()
        return self.lines

    # child runs: helper fan-out and pipeline items run in child bundles that the translator writes
    def record_top(self, top):
        """Records the top-level declarations and the names the script changes after their declaration, which a child
        run cannot share."""
        self.top_stmts = top
        for st in top:
            if st["k"] == "fundecl":
                self.top_decls[st["name"]] = ("function", st, st)
            elif st["k"] == "var":
                for pattern, init in st["decls"]:
                    for name in pattern_names(pattern):
                        kind = st["kind"] if pattern[0] == "id" else "destructured"
                        self.top_decls[name] = (kind, init, st)
        self.mutated = mutated_names(top)

    def resolves_to_top(self, name):
        """Whether `name` here means the top-level declaration of that name, not a local that shadows it."""
        for scope in reversed(self.scopes):
            if name in scope:
                return scope is self.scopes[0]
        return False

    def is_top_function(self, name):
        if name not in self.top_decls or not self.resolves_to_top(name):
            return False
        kind, node, _ = self.top_decls[name]
        return kind == "function" or (kind == "const" and node is not None and node["k"] in ("arrow", "fnexpr")
                                      and name not in self.mutated)

    def shareable(self, name):
        """Whether a child run can declare `name` itself and get the same value: a function, or a `const` that nothing
        changes and whose value has no side effect to repeat (no agent, parallel, pipeline, phase or log)."""
        kind, node, _ = self.top_decls[name]
        if kind == "function":
            return True
        if kind != "const" or node is None or name in self.mutated:
            return False
        if node["k"] in ("arrow", "fnexpr"):
            return True
        return not contains_call_of(node, EFFECT_CALLS)

    def child_closure(self, roots, construct, line):
        """The top-level names a child run needs, in source order, starting from the free names in `roots`. A name the
        child cannot share is reported as `<construct>:<name>`; the result is None then."""
        needed = set()
        bad = []
        stack = list(roots)
        while stack:
            name = stack.pop()
            if name in needed or name in bad or name not in self.top_decls:
                continue  # a global, `args` or an unknown name: the child's own translation judges it
            if not self.shareable(name):
                bad.append(name)
                continue
            needed.add(name)
            kind, node, st = self.top_decls[name]
            stack.extend(free_names(st if kind == "function" else node))
        for name in sorted(bad):
            self.problem(f"{construct}:{name}", line)
        if bad:
            return None
        return self.declarations_of(needed)

    def declarations_of(self, names):
        """The top-level statements that declare `names`, in source order, each `const` with only the needed names."""
        out = []
        for st in self.top_stmts:
            if st["k"] == "fundecl" and st["name"] in names:
                out.append(st)
            elif st["k"] == "var":
                decls = [(pattern, init) for pattern, init in st["decls"]
                         if pattern[0] == "id" and pattern[1] in names]
                if decls:
                    out.append(dict(st, decls=decls))
        return out

    def child_name(self, suffix, line):
        """A child bundle's name, `<bundle>-<suffix>`, checked against the bundle-name rule and for collisions."""
        name = f"{self.bundle_name}-{suffix}"
        if not BUNDLE_NAME_RE.match(name):
            self.problem("invalid_child_name", line)
        elif name == AGENT_CALL_BUNDLE:
            self.problem("child_name_collision", line)
        return name

    def child_ref(self, name):
        return f"{name}@{self.version}"

    def fan_out_check(self, nodes, line):
        """A fan-out inside a child run would need a grandchild run, which step one does not write."""
        if contains_call_of(nodes, FAN_OUT_CALLS):
            self.problem("nested_fan_out_in_stage", line)
            return False
        return True

    def helper_child(self, helper, arity, line):
        """The child bundle that runs top-level `helper` for one fan-out item, made once per helper."""
        name = self.child_name("fn-" + kebab(helper), line)
        spec = self.child_specs.get(name)
        if spec is not None and spec.get("helper") != helper:
            self.problem("child_name_collision", line)  # two helpers whose names differ only in case or `_`
            return name
        if spec is None:
            kind, node, st = self.top_decls[helper]
            body = st if kind == "function" else node
            ok = self.fan_out_check(body, line)
            decls = self.child_closure([helper], "parallel_helper_free_variable", line)
            spec = {"kind": "helper", "helper": helper, "arity": 0, "decls": decls, "ok": ok and decls is not None,
                    "line": line}
            self.child_specs[name] = spec
            self.children.append(name)
        spec["arity"] = max(spec["arity"], arity)
        return name

    def pipeline_call(self, args, line):
        """`pipeline(items, ...stages)`: one child run per item, which runs every stage on it in order."""
        if len(args) < 2:
            self.problem("pipeline_arity", line)
            self.drain(args)
            return "nil"
        stages = args[1:]
        if stages[-1]["k"] == "object":
            self.problem("pipeline_option", line)
            return "nil"
        roots = []
        good = True
        for stage in stages:
            if stage["k"] in ("arrow", "fnexpr"):
                roots.extend(free_names(stage))
            elif stage["k"] == "id" and self.is_top_function(stage["name"]):
                roots.append(stage["name"])
            else:
                self.problem("pipeline_stage", stage["line"])
                good = False
        self.parallel_calls += 1
        items = self.expr(args[0])
        name = self.child_name(f"pipe-{len([c for c in self.child_specs.values() if c['kind'] == 'pipeline']) + 1}",
                               line)
        if good:
            for stage in stages:
                if stage["k"] in ("arrow", "fnexpr"):
                    good = self.fan_out_check(stage, line) and good
                else:
                    kind, node, st = self.top_decls[stage["name"]]
                    good = self.fan_out_check(st if kind == "function" else node, line) and good
        decls = self.child_closure(roots, "pipeline_stage_free_variable", line) if good else None
        self.child_specs[name] = {"kind": "pipeline", "stages": stages, "decls": decls,
                                  "ok": good and decls is not None, "line": line}
        self.children.append(name)
        return f"{self.use('js_pipeline')}({items}, {lua_quote(self.child_ref(name))}, args)"

    def finalize_children(self):
        """Translates each child bundle's body with a translator of its own and adds its files. The child holds the
        parent's grant, so its calls add to the parent's grant limits."""
        for name in self.children:
            spec = self.child_specs[name]
            if not spec["ok"]:
                continue
            child = Translator(self.problems, self.repository, self.default_model, self.default_effort,
                               self.default_vendor, self.command_prefixes, name=name, version=self.version, child=True,
                               max_run_usd=self.max_run_usd)
            child.tainted = set(self.tainted)
            child.script = self.script
            child.literals = dict(self.literals)
            child.parallel_depth = 1  # every child of a fan-out shares the root run's worktree
            body = child.child_program(spec)
            self.absorb(child)
            what = {"pipeline": "one pipeline item", "inline": "one parallel item with a body of its own"}.get(
                spec["kind"]) or "one fan-out item of " + spec["helper"]
            main = assemble_main(child, child_header(self.bundle_name, what, child.meaning), body, child=True)
            self.child_files[name] = {"bundle.json": manifest_text(name, self.version, None, steps=taken_steps(child, True)),
                                      "main.lua": main}

    def absorb(self, child):
        """Adds a child's calls to this bundle's grant and its meaning changes to this report."""
        self.meaning.extend(child.meaning)
        self.tries_seen |= child.tries_seen  # a try in a child's body was translated there
        self.agent_calls += child.agent_calls
        self.isolated_calls += child.isolated_calls
        self.vendors |= child.vendors
        for vendor, models in child.models.items():
            self.models.setdefault(vendor, set()).update(models)
        for vendor, efforts in child.efforts.items():
            self.efforts.setdefault(vendor, set()).update(efforts)
        self.tools |= child.tools
        self.budgets.extend(child.budgets)
        self.deadlines.extend(child.deadlines)
        self.commands |= child.commands

    def child_program(self, spec):
        """The body of a child bundle: the top-level declarations it needs, then the call of the helper or the stages
        on its input, under `pcall`, so a throw makes the item null and nothing else does."""
        decls = spec["decls"]
        names = list(dict.fromkeys(declared_names_list(decls)))
        self.record_top(decls)
        self.scopes.append(set(names))
        self.top_names = [lua_name(n) for n in names]
        self.pretaint(decls)
        self.run([s for s in decls if s["k"] == "fundecl"] + [s for s in decls if s["k"] != "fundecl"], top=True)
        if spec["kind"] == "helper":
            params = ", ".join(f"js_input.params.a{i + 1}" for i in range(spec["arity"]))
            self.emit("local js_ok, js_value = pcall(function()")
            self.emit(f"  return {lua_name(spec['helper'])}({params})")
            self.emit("end)")
        elif spec["kind"] == "inline":
            self.scopes.append(set(spec["captures"]))
            for name in spec["captures"]:
                self.emit(f"local {lua_name(name)} = js_input.params[{lua_quote(name)}]")
            text = self.function_text([], lambda: self.function_body(spec["body"]))
            self.emit(f"local js_ok, js_value = pcall({text})")
            self.scopes.pop()
        else:
            stages = []
            for index, stage in enumerate(spec["stages"]):
                if stage["k"] == "id":
                    stages.append(lua_name(stage["name"]))
                else:
                    stage_name = f"js_stage_{index + 1}"
                    self.emit(f"local {stage_name} = {self.expr(stage)}")
                    stages.append(stage_name)
            self.emit("local js_ok, js_value = pcall(function()")
            self.emit("  local js_item = js_input.item")
            self.emit("  local js_prev = js_item")
            for stage in stages:
                self.emit(f"  js_prev = {stage}(js_prev, js_item, js_input.index)")
            self.emit("  return js_prev")
            self.emit("end)")
        self.emit(f"return {self.use('js_child_finish')}(js_ok, js_value)")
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
            if self.try_frames:
                self.try_frames[-1]["tags"].add("return")
                self.emit(f"do return {{k = \"return\", v = {value}}} end")
            elif self.func_depth == 0:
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
        elif k in ("break", "continue"):
            if self.loops:
                if k == "break":
                    self.emit("break")
                else:
                    self.loops[-1]["continue"] = True
                    self.emit(f"goto {self.loops[-1]['label']}")
            elif self.try_frames and self.try_frames[-1]["loop_outside"]:
                # The loop is outside the try's closure: the tag leaves the closure, and the code after the pcall acts.
                self.try_frames[-1]["tags"].add(k)
                self.emit(f"do return {{k = \"{k}\"}} end")
            else:
                self.problem(f"{k}_outside_loop", st["line"])
        elif k == "throw":
            self.throw_stmt(st)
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
            self.general_try(st)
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

    def general_try(self, st):
        """`try { A } catch (e) { B }`: A runs in a closure under `pcall`, with the try depth raised so the script's own
        checks and `throw` raise an error the `pcall` catches instead of ending the run. An activity failure, a library
        refusal, a child that did not complete and an engine limit end the run through `workflow.fail` or the engine, which
        no `pcall` catches. B runs with `e` bound to the caught value."""
        line = st["line"]
        if st["finally"] or st["handler"] is None:
            self.problem("try_finally", line)
            return
        param = st["param"]
        if param is not None and param[0] != "id":
            self.problem("catch_binding_pattern", line)
            return
        self.meaning_change("catch_narrower", line)
        tag, ok, err = self.fresh("js_t"), self.fresh("js_ok"), self.fresh("js_e")
        frame = {"tags": set(), "loop_outside": bool(self.loops) or bool(self.try_frames and
                                                                              self.try_frames[-1]["loop_outside"])}
        if param is not None and self.refs_taint(st["block"]):
            self.tainted.add(param[1])  # the caught value may carry another agent's output
        self.use("js_throw" if self.child else "js_try")
        self.emit("do")
        self.indent += 1
        self.emit(f"local {tag}")
        if not self.child:
            self.emit(f"js_try_depth = js_try_depth + 1")
        self.emit(f"local {ok}, {err} = pcall(function()")
        self.closure_body(st["block"], frame)
        self.emit("end)")
        if not self.child:
            self.emit(f"js_try_depth = js_try_depth - 1")
        self.emit(f"if {ok} then")
        self.emit(f"  {tag} = {err}")
        self.emit("else")
        name = lua_name(param[1]) if param is not None else "_"
        self.indent += 1
        self.emit(f"{tag} = (function({name})")
        self.closure_body(st["handler"], frame, [param[1]] if param is not None else [])
        self.emit(f"end)(js_caught({err}))")
        self.indent -= 1
        self.emit("end")
        self.act_on_tag(tag, frame["tags"], line)
        self.indent -= 1
        self.emit("end")

    def closure_body(self, stmts, frame, params=()):
        """The statements of a try body or handler, inside the closure the caller opened: no loop of the enclosing code is
        reachable by `break` or `continue` from here, so those leave as tags."""
        saved = self.loops
        self.loops = []
        self.try_frames.append(frame)
        self.scopes.append(set(params))
        self.indent += 1
        self.body(stmts)
        self.indent -= 1
        self.scopes.pop()
        self.try_frames.pop()
        self.loops = saved

    def act_on_tag(self, tag, tags, line):
        """After a try: does what a `return`, `break` or `continue` inside it asked for, or passes the tag on to the
        enclosing try's closure."""
        if not tags:
            return
        self.emit(f"if {tag} ~= nil then")
        self.indent += 1
        if "return" in tags:
            if self.try_frames:
                self.try_frames[-1]["tags"].add("return")
                self.emit(f"if {tag}.k == \"return\" then return {tag} end")
            elif self.func_depth == 0:
                self.emit(f"if {tag}.k == \"return\" then return wf.finish({tag}.v) end")
            else:
                self.emit(f"if {tag}.k == \"return\" then return {tag}.v end")
        for k in ("break", "continue"):
            if k not in tags:
                continue
            if self.loops:
                if k == "break":
                    self.emit(f"if {tag}.k == \"break\" then break end")
                else:
                    self.loops[-1]["continue"] = True
                    self.emit(f"if {tag}.k == \"continue\" then goto {self.loops[-1]['label']} end")
            elif self.try_frames:
                self.try_frames[-1]["tags"].add(k)
                self.emit(f"if {tag}.k == \"{k}\" then return {tag} end")
            else:
                self.problem(f"{k}_outside_loop", line)
        self.indent -= 1
        self.emit("end")

    def throw_stmt(self, st):
        """`throw x`: the thrown value is what a `catch` binds; outside every `try` the run ends with `script_error`, and
        in a child run the item is null."""
        expr = st["expr"]
        is_error = expr["k"] == "new" and expr["callee"]["k"] == "id" and expr["callee"]["name"] == "Error"
        if not self.child and not self.raising:
            self.use("js_error")
            self.emit(f"wf.fail(\"script_error\", {self.throw_message(expr)})")
            return
        value = self.fresh("js_v")
        if is_error:
            message = self.expr(expr["args"][0]) if expr["args"] else lua_quote("error")
            self.emit(f"local {value} = {{name = \"Error\", message = {self.use('js_str')}({message})}}")
            text = f"{value}.message"
        else:
            self.emit(f"local {value} = {self.expr(expr)}")
            text = f"{self.use('js_str')}({value})"
        if self.child:
            self.emit(f"{self.use('js_throw')}(\"stage_threw\", {text}, {value}, true)")
        else:
            self.use("js_try")
            self.emit(f"js_raise_value({value}, {text})")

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
            elif pattern[0] == "arr":
                if init is None:
                    self.problem("destructuring_without_value", st["line"])
                    continue
                self.taint(pattern_names(pattern), init)
                if not self.is_list_value(init, set()):
                    self.meaning_change("array_pattern_on_list", st["line"])
                # One evaluation of the value, then an indexed read per name; a hole reads nothing.
                temp = self.fresh("_d")
                self.emit(f"local {temp} = {self.expr(init)}")
                for index, name in enumerate(pattern[1]):
                    if name is not None:
                        target = lua_name(name)
                        self.emit(f"{target} = {temp}[{index + 1}]" if top else f"local {target} = {temp}[{index + 1}]")

    def is_list_value(self, node, active):
        """Whether `node` is known to be an array: a literal, the answer of `parallel` or `pipeline`, a method that
        returns one, or a `const` bound to one. JavaScript's array pattern also reads a string's characters and a Set's
        elements; the bundle reads positions of a list only."""
        node = unwrap_await(node)
        k = node["k"]
        if k == "array":
            return True
        if k == "call":
            callee = node["callee"]
            if callee["k"] == "id":
                return callee["name"] in FAN_OUT_CALLS and not self.lookup(callee["name"])
            if callee["k"] == "member":
                return callee["name"] in LIST_METHODS or (
                    callee["name"] in ("keys", "entries") and callee["obj"]["k"] == "id" and callee["obj"]["name"] == "Object")
            return False
        if k == "id" and self.script is not None and node["name"] not in active:
            places = self.script_bindings().get(node["name"], [])
            if len(places) == 1 and places[0][0] == "var" and places[0][1] == "const" and places[0][2] is not None:
                return self.is_list_value(places[0][2], active | {node["name"]})
        return False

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
        fail = self.use("js_throw") if self.child else self.check_fail()
        self.emit(f"  {fail}(\"agent_failed\", {self.failure_message(reply, line)})")
        self.emit("end")

    def check_fail(self):
        """The call a script-level check of the parent makes: `js_raise` when the script has a `try`, so the check is
        caught inside one and ends the run outside every one; `wf.fail` otherwise."""
        if self.raising:
            self.use("js_try")
            return "js_raise"
        return "wf.fail"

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
            if self.try_frames:
                self.try_frames[-1]["tags"].add("return")
                self.emit(f"do return {{k = \"return\", v = {value}}} end")
            else:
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
                # Items that hold another agent's output reach every stage.
                if args and self.refs_taint(args[0]):
                    for stage in args[1:]:
                        if stage["k"] in ("arrow", "fnexpr"):
                            self.tainted.update(pattern_names_list(stage["params"]))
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
            if self.parallel_depth and not info["isolated"]:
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
        saved = (self.lines, self.indent, self.loops, self.try_frames)
        names = [p[1] for p in params if p[0] == "id"]
        self.lines, self.indent, self.loops, self.try_frames = [], 0, [], []
        self.func_depth += 1
        self.scopes.append(set(names))
        self.indent = 1
        emit_body()
        self.indent = 0
        self.scopes.pop()
        self.func_depth -= 1
        body = "\n".join(self.lines)
        self.lines, self.indent, self.loops, self.try_frames = saved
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
            if name in FAN_OUT_CALLS and self.child:
                self.problem("nested_fan_out_in_stage", line)
                self.drain(args)
                return "nil"
            if name == "parallel":
                return self.parallel_call(args, line)
            if name == "pipeline":
                return self.pipeline_call(args, line)
            if name in ("phase", "log") and len(args) == 1:
                if name == "phase":
                    if self.child:
                        self.meaning_change("helper_phase_in_child", line)
                    return f"wf.phase({self.expr(args[0])})"
                return f"wf.log({self.use('js_str')}({self.expr(args[0])}))"
            if name in ("phase", "log"):
                self.problem(f"arity:{name}", line)
                return "nil"
            if name == "String" and len(args) == 1:
                return f"{self.use('js_str')}({self.expr(args[0])})"
            if name == "Boolean" and len(args) == 1:
                return f"{self.use('js_truthy')}({self.expr(args[0])})"
            if name in KNOWN_GLOBALS:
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
        return f"{self.use('js_agent')}({prompt}, {options})"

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
        prompt or `system` keeps the read-only set.

        Options built in a variable (a `const` object, a spread of one, `Object.assign` onto a literal, or a helper's
        parameter whose every call passes one) are resolved here into the option sets the call can see. The keys that
        decide the grant or the cost must resolve to literals in every set; the others are read when the run has them."""
        info = {"tools": None, "system": None, "commands": False, "implicit": False, "isolated": False}
        literal = node is None or (node["k"] == "object" and all(p[0] == "prop" for p in node["props"]))
        if literal:
            emit = node
            variants = [{prop[1]: prop[2] for prop in node["props"]}] if node is not None else [{}]
        else:
            resolved = self.resolve_options(node, line)
            if resolved is None:
                return "nil", info
            emit, variants = resolved
        problems_before, meaning_before = len(self.problems), len(self.meaning)
        seen = set()
        for values in variants:
            for key, value in values.items():
                if (key, id(value)) in seen:
                    continue
                seen.add((key, id(value)))
                vline = value.get("line", line)
                if key == "isolation":
                    if not (value["k"] == "str" and value["value"] == "worktree"):
                        self.problem("unsupported_option:isolation", vline)
                elif key == "agentType":
                    self.problem("unsupported_option:" + key, vline)
                elif key not in AGENT_OPTION_KEYS:
                    self.problem("agent_option:" + key, vline)
        isolated = {"isolation" in values and values["isolation"]["k"] == "str"
                    and values["isolation"]["value"] == "worktree" for values in variants}
        if len(isolated) > 1:
            self.problem("dynamic_option:isolation", line)
        elif True in isolated:
            # A worktree of the call's own: agent.run version 3, under the grant's isolated_worktrees.
            info["isolated"] = True
            self.isolated_calls += 1
            self.meaning_change("isolated_worktree", variants[0]["isolation"].get("line", line))
        tainted = self.refs_taint(prompt) or any(self.refs_taint(values.get("system")) for values in variants)
        outcomes = []
        for values in variants:
            outcome = self.record_grant(values, line, tainted)
            if outcome not in outcomes:
                outcomes.append(outcome)
        if len(outcomes) > 1:
            self.problem("dynamic_option:tools", line)
        info["tools"], info["commands"], info["implicit"] = outcomes[0]
        info["system"] = next((values["system"] for values in variants if "system" in values), None)
        schema = self.check_schemas(variants, line)
        # One call reports each problem and meaning change once, however many option sets it can see.
        self.problems[problems_before:] = list(dict.fromkeys(self.problems[problems_before:]))
        self.meaning[meaning_before:] = list(dict.fromkeys(self.meaning[meaning_before:]))
        if emit is None:
            props = []
        elif emit["k"] == "object":
            props = list(emit["props"])
        else:
            props = [("spread", emit)]
        if schema is not None:
            # The strict form of the Codex call's schema, written last: it is the one the call gets.
            index = max((i for i, prop in enumerate(props) if prop[0] == "prop" and prop[1] == "schema"), default=None)
            prop = ("prop", "schema", schema, line)
            if index is None:
                props.append(prop)
            else:
                props[index] = prop
        if info["implicit"]:
            # The default is written into the call, so the library's own default never stands in for it.
            items = [{"k": "str", "value": tool, "line": line} for tool in info["tools"]]
            props.append(("prop", "tools", {"k": "array", "items": items, "line": line}, line))
            if info["commands"]:
                props.append(("prop", "commands", {"k": "bool", "value": True, "line": line}, line))
        elif info["commands"]:
            # `Bash` is not a tool of the host: the call runs commands under the grant's prefixes instead.
            props = [prop for prop in props if prop[0] != "prop" or prop[1] != "tools"]
            kept = [tool for tool in info["tools"] if tool != "Bash"]
            if kept or not literal:
                # Options built elsewhere may still hold `Bash`: the list written last is the one the call gets.
                items = [{"k": "str", "value": tool, "line": line} for tool in (kept or DEFAULT_TOOLS)]
                props.append(("prop", "tools", {"k": "array", "items": items, "line": line}, line))
            props.append(("prop", "commands", {"k": "bool", "value": True, "line": line}, line))
        # A call the script leaves to the session's model or effort gets the operator's choice, in the call itself, so
        # the library's own default never stands in for it; so does the vendor, when the operator names one. When only
        # some of the option sets name it, the choice goes first, so a set that names it wins.
        for key, value in (("vendor", self.default_vendor), ("model", self.default_model),
                           ("effort", self.default_effort)):
            named = [key in values for values in variants]
            if value is None or all(named):
                continue
            prop = ("prop", key, {"k": "str", "value": value, "line": line}, line)
            if any(named):
                props.insert(0, prop)
            else:
                props.append(prop)
        # A call that names no cap gets the run's: the ceiling as its budget (not for Codex, which has none) and the
        # grant's greatest deadline. When only some option sets name one, the cap goes first, so a set that names it wins.
        codex = any(values.get("vendor", {}).get("value") == "codex" or ("vendor" not in values and
                                                                         self.default_vendor == "codex")
                    for values in variants)
        caps = [("deadline_ms", {"k": "num", "text": str(CALL_DEADLINE_MS), "line": line})]
        if not codex:
            caps.insert(0, ("max_budget_usd", {"k": "num", "text": number_lua(self.call_budget()), "line": line}))
        front = []
        for key, value in caps:
            named = [key in values for values in variants]
            if all(named):
                continue
            if any(named) or not literal:
                front.append(("prop", key, value, line))
            else:
                props.append(("prop", key, value, line))
        props[0:0] = front
        # A refused tool use does not end the call: it returns the vendor's answer and its refusals, as Claude Code
        # goes on after one. Written last, so the script cannot turn it off.
        props.append(("prop", "on_refusal", {"k": "str", "value": "return", "line": line}, line))
        return self.expr({"k": "object", "props": props, "line": line}), info

    def check_schemas(self, variants, line):
        """Checks the literal schemas of one call's option sets and returns the node to write as the call's schema, or
        None when the call keeps the script's own.

        A schema over 16384 bytes is refused for either vendor, as the host refuses it. On a Codex call a literal schema
        is made strict (`schema_made_strict`) or, when a keyword outside the strict subset remains, refused as
        `schema_not_strict:<pointer>`, the host's own reason. A Codex schema the translator cannot read as a literal
        (`schema_unchecked`), or that differs between the option sets, is left to the host's check."""
        replaced = []
        unchecked = False
        for values in variants:
            node = values.get("schema")
            if node is None:
                continue
            vline = node.get("line", line)
            vendor = self.variant_vendor(values)
            codex = vendor == "codex"
            ok, value = self.schema_literal(node)
            if not ok:
                unchecked = unchecked or codex or vendor is None
                continue
            if vendor is None:
                # The vendor is unknown, so whether the schema must be strict is too: the host's check at the call stands.
                unchecked = True
            changed = False
            if codex:
                value, changed = make_strict(value)
                pointer = strict_violation(value)
                if pointer is not None:
                    self.problem("schema_not_strict:" + pointer, vline)
                    continue
            if minified_size(value) > MAX_SCHEMA_BYTES:
                self.problem("schema_too_large", vline)
            elif codex and changed:
                replaced.append((value, vline))
        every = all("schema" in values and self.variant_vendor(values) == "codex" for values in variants)
        if replaced and (len(variants) == 1 or (every and len(replaced) == len(variants)
                                                and all(value == replaced[0][0] for value, _ in replaced))):
            self.meaning_change("schema_made_strict", replaced[0][1])
            return json_node(replaced[0][0], replaced[0][1])
        if unchecked or replaced:
            self.meaning_change("schema_unchecked", line)
        return None

    def variant_vendor(self, values):
        """The vendor of a call with these options: its literal `vendor`, else `--default-vendor`, else Claude; None when
        `vendor` is not a literal, which the call's other checks refuse and a schema check must not guess."""
        node = values.get("vendor")
        if node is None:
            return self.default_vendor or "claude"
        return node["value"] if node["k"] == "str" else None

    def schema_literal(self, node):
        """(True, the JSON value) when `node` is a literal the translator can read at translate time: strings, numbers,
        booleans, null, arrays and objects of them, or a top-level `const` that holds one; else (False, None)."""
        return self.json_literal(node, set())

    def json_literal(self, node, active):
        k = node["k"]
        if k == "str":
            return True, node["value"]
        if k == "bool":
            return True, node["value"]
        if k == "null":
            return True, None
        if k == "num":
            text = node["text"].replace("_", "")
            if re.fullmatch(r"\d+", text):
                return True, int(text)
            if re.fullmatch(r"0[xX][0-9a-fA-F]+", text):
                return True, int(text, 16)
            try:
                return (True, float(text)) if re.fullmatch(r"(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?", text) else (False, None)
            except ValueError:
                return False, None
        if k == "unary" and node["op"] == "-" and node["e"]["k"] == "num":
            ok, value = self.json_literal(node["e"], active)
            return (True, -value) if ok else (False, None)
        if k == "array":
            items = []
            for item in node["items"]:
                if item["k"] == "spread":
                    return False, None
                ok, value = self.json_literal(item, active)
                if not ok:
                    return False, None
                items.append(value)
            return True, items
        if k == "object":
            fields = {}
            for prop in node["props"]:
                if prop[0] != "prop":
                    return False, None
                ok, value = self.json_literal(prop[2], active)
                if not ok:
                    return False, None
                fields[str(prop[1])] = value
            return True, fields
        if k == "id" and self.script is not None and node["name"] not in active:
            places = self.script_bindings().get(node["name"], [])
            if len(places) == 1 and places[0][0] == "var" and places[0][1] == "const" and places[0][2] is not None \
                    and node["name"] not in mutated_names(self.script):
                return self.json_literal(places[0][2], active | {node["name"]})
        return False, None

    # options built in a variable
    def resolve_options(self, node, line):
        """`node` as (the expression to emit, the option sets it can hold), or None after naming the problem."""
        if self.script is None:
            self.problem("dynamic_options", line)
            return None
        failure = []
        variants = self.option_variants(node, failure, set())
        if variants is None:
            for name in dict.fromkeys(failure or ["dynamic_options"]):
                self.problem(name, line)
            return None
        return self.assign_as_object(node), variants

    def assign_as_object(self, node):
        """`Object.assign({...}, a, b)` as the object `{..., ...a, ...b}`: the same value, as the target is a literal."""
        if self.is_object_assign(node):
            first, rest = node["args"][0], node["args"][1:]
            return {"k": "object", "props": list(first["props"]) + [("spread", arg) for arg in rest],
                    "line": node["line"]}
        return node

    def is_object_assign(self, node):
        callee = node.get("callee") if node["k"] == "call" else None
        return (callee is not None and callee["k"] == "member" and callee["name"] == "assign"
                and callee["obj"]["k"] == "id" and callee["obj"]["name"] == "Object"
                and "Object" not in self.script_bindings() and node["args"] and node["args"][0]["k"] == "object"
                and all(arg["k"] != "spread" for arg in node["args"]))

    def option_variants(self, node, failure, active):
        """The option sets `node` can hold when the run reaches it, each a key to the expression that gives its value,
        or None (with the problem's name in `failure`) when one cannot be known before the run."""
        k = node["k"]
        if k == "null":
            return [{}]
        if k == "call" and self.is_object_assign(node):
            node = self.assign_as_object(node)
            k = "object"
        if k == "object":
            variants = [{}]
            for prop in node["props"]:
                if prop[0] == "prop":
                    for values in variants:
                        values[prop[1]] = prop[2]
                elif prop[0] == "spread":
                    inner = self.option_variants(prop[1], failure, active)
                    if inner is None:
                        if not failure:
                            failure.append("dynamic_options_spread")
                        return None
                    variants = [{**values, **more} for values in variants for more in inner]
                    if len(variants) > 64:
                        failure.append("dynamic_options")
                        return None
                else:
                    failure.append("dynamic_options")
                    return None
            return variants
        if k == "id":
            return self.name_variants(node["name"], failure, active)
        return None

    def script_bindings(self):
        """Every name the whole script declares, to the places that declare it: ("var", kind, init), ("param",
        function name or None, index) or ("other",)."""
        if self.bindings is not None:
            return self.bindings
        found = {}

        def add(name, place):
            found.setdefault(name, []).append(place)

        def walk(n, owner=None):
            if isinstance(n, dict):
                k = n.get("k")
                if k == "fundecl":
                    add(n["name"], ("other",))
                    for index, pattern in enumerate(n["params"]):
                        for name in pattern_names(pattern):
                            add(name, ("param", n["name"] if pattern[0] == "id" else None, index))
                    walk(n["body"])
                    return
                if k == "var":
                    for pattern, init in n["decls"]:
                        if pattern[0] == "id":
                            add(pattern[1], ("var", n["kind"], init))
                            if init is not None and init["k"] in ("arrow", "fnexpr"):
                                walk_function(init, pattern[1] if n["kind"] == "const" else None)
                            elif init is not None:
                                walk(init)
                        else:
                            for name in pattern_names(pattern):
                                add(name, ("other",))
                            walk(init)
                    return
                if k in ("arrow", "fnexpr"):
                    walk_function(n, None)
                    return
                if k == "forof":
                    for name in pattern_names(n["pattern"]):
                        add(name, ("other",))
                elif k == "try" and n.get("param") is not None:
                    for name in pattern_names(n["param"]):
                        add(name, ("other",))
                for value in n.values():
                    walk(value)
            elif isinstance(n, (list, tuple)):
                for value in n:
                    walk(value)

        def walk_function(fn, name):
            for index, pattern in enumerate(fn["params"]):
                for param in pattern_names(pattern):
                    add(param, ("param", name if pattern[0] == "id" else None, index))
            walk(fn["body"])

        walk(self.script)
        self.bindings = found
        return found

    def name_variants(self, name, failure, active):
        places = self.script_bindings().get(name, [])
        if len(places) != 1 or name in active:
            # Not declared, declared more than once (so which one a use means depends on scope), or a cycle.
            failure.append("dynamic_options")
            return None
        place = places[0]
        active = active | {name}
        if place[0] == "var" and place[2] is not None:
            if name in mutated_names(self.script) and not self.display_only_changes(name, failure):
                return None
            if place[1] != "const" and self.reassigned(name):
                failure.append("dynamic_options")
                return None
            return self.option_variants(place[2], failure, active)
        if place[0] == "param" and place[1] is not None:
            if name in mutated_names(self.script):
                failure.append("dynamic_options")
                return None
            return self.parameter_variants(place[1], place[2], failure, active)
        failure.append("dynamic_options")
        return None

    def reassigned(self, name):
        def walk(n):
            if isinstance(n, dict):
                if n.get("k") in ("assign", "update") and is_id(n["target"], name):
                    return True
                return any(walk(v) for v in n.values())
            if isinstance(n, (list, tuple)):
                return any(walk(v) for v in n)
            return False
        return walk(self.script)

    def display_only_changes(self, name, failure):
        """Whether every change the script makes to the options object `name` sets one key that only shapes the output
        or the display (`name.label = ...`). A change to a key that decides the grant or the cost is named."""
        ok = True

        def walk(n):
            nonlocal ok
            if isinstance(n, dict):
                k = n.get("k")
                target = n.get("target") if k in ("assign", "update") else None
                if target is not None and target["k"] in ("id", "member", "index") and path_root(target) == name:
                    if k == "assign" and n["op"] == "=" and target["k"] == "member" and is_id(target["obj"], name):
                        key = target["name"]
                        if key == "agentType":
                            failure.append("unsupported_option:agentType")
                            ok = False
                        elif key in STATIC_OPTION_KEYS:
                            failure.append("dynamic_option:" + key)
                            ok = False
                        elif key not in AGENT_OPTION_KEYS:
                            failure.append("agent_option:" + key)
                            ok = False
                    else:
                        failure.append("dynamic_options")
                        ok = False
                elif k == "call" and n["callee"]["k"] == "member" and n["callee"]["name"] in ("push", "sort", "add") \
                        and path_root(n["callee"]["obj"]) == name:
                    failure.append("dynamic_options")
                    ok = False
                for value in n.values():
                    walk(value)
            elif isinstance(n, (list, tuple)):
                for value in n:
                    walk(value)

        walk(self.script)
        return ok

    def parameter_variants(self, function, index, failure, active):
        """The option sets a helper's parameter can hold: the union over every call of the helper, each of which must
        pass options the translator can resolve. A helper used other than by calling it has calls the translator
        cannot see."""
        calls = []
        uses = 0

        def walk(n):
            nonlocal uses
            if isinstance(n, dict):
                if n.get("k") == "id" and n["name"] == function:
                    uses += 1
                if n.get("k") == "call" and is_id(n["callee"], function):
                    calls.append(n)
                for value in n.values():
                    walk(value)
            elif isinstance(n, (list, tuple)):
                for value in n:
                    walk(value)

        walk(self.script)
        if not calls or uses != len(calls):
            failure.append("dynamic_options")
            return None
        variants = []
        for call in calls:
            if any(arg["k"] == "spread" for arg in call["args"]):
                failure.append("dynamic_options")
                return None
            if index >= len(call["args"]):
                more = [{}]
            else:
                more = self.option_variants(call["args"][index], failure, active | {function})
                if more is None:
                    if not failure:
                        failure.append("dynamic_options")
                    return None
            for values in more:
                if values not in variants:
                    variants.append(values)
        return variants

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
            self.record_number(values, "max_budget_usd", self.call_budget(), self.budgets, float, line)
        self.record_number(values, "deadline_ms", CALL_DEADLINE_MS, self.deadlines, lambda t: int(float(t)), line)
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
        kinds = self.item_kinds(args[0])
        self.parallel_depth += 1
        try:
            if kinds & {"helper", "inline"} and "bad" not in kinds:
                # A helper or a thunk with a body runs in a child run; an agent thunk beside one does too.
                return f"{self.use('js_fanout')}(\"fanout\", {self.fan_out_list(args[0], line)}, {opts}, args)"
            thunks = self.thunk_list(args[0], line)
        finally:
            self.parallel_depth -= 1
        return f"{self.use('js_parallel')}({thunks}, {opts})"

    def item_kinds(self, node):
        """What the items of a `parallel` are: `helper` for a thunk that calls a top-level helper, `agent` for a thunk
        that is one agent call, `inline` for any other thunk (a block body, `async`, another expression), which runs in a
        child run of its own, and `bad` for an item that is not a thunk."""
        if node["k"] == "array":
            if any(item["k"] == "spread" for item in node["items"]):
                return {"agent"}
            items = node["items"]
        elif node["k"] == "call" and node["callee"]["k"] == "member" and node["callee"]["name"] == "map" \
                and len(node["args"]) == 1 and node["args"][0]["k"] == "arrow" and node["args"][0]["kind"] == "expr":
            items = [node["args"][0]["body"]]
        else:
            return {"agent"}
        return {self.item_kind(item) for item in items} or {"agent"}

    def item_kind(self, item):
        if self.helper_thunk(item):
            return "helper"
        if item["k"] not in ("arrow", "fnexpr") or item["params"]:
            return "bad"
        if item["k"] == "arrow" and item["kind"] == "expr" and self.agent_thunk_body(item["body"]):
            return "agent"
        return "inline"

    def agent_thunk_body(self, body):
        """Whether an expression thunk's body is one agent call, or one agent call with `.then`."""
        body = unwrap_await(body)
        if is_agent_call(body) and not self.lookup("agent"):
            return True
        return (body["k"] == "call" and body["callee"]["k"] == "member" and body["callee"]["name"] == "then"
                and len(body["args"]) == 1 and is_agent_call(unwrap_await(body["callee"]["obj"]))
                and not self.lookup("agent"))

    def helper_thunk(self, node):
        """The call in `() => helper(...)`, when `helper` is a top-level function, or None."""
        if node["k"] != "arrow" or node["kind"] != "expr" or node["params"]:
            return None
        body = unwrap_await(node["body"])
        if body["k"] == "call" and body["callee"]["k"] == "id" and body["callee"]["name"] not in EFFECT_CALLS \
                and self.is_top_function(body["callee"]["name"]):
            return body
        return None

    def fan_out_item(self, node, line, captures=()):
        """One fan-out item: `{workflow = "<child>@N", params = {a1 = ..., ...}}`; its arguments are data. A thunk that
        is not a helper call runs its own body in a child run of its own (`inline_item`)."""
        if self.item_kind(node) != "helper":
            return self.inline_item(node, line, captures)
        call = self.helper_thunk(node)
        helper = call["callee"]["name"]
        for arg in call["args"]:
            if arg["k"] in ("arrow", "fnexpr"):
                self.problem("fan_out_function_argument", arg["line"])
        name = self.helper_child(helper, len(call["args"]), line)
        params = ", ".join(f"a{i + 1} = {self.expr(arg)}" for i, arg in enumerate(call["args"]))
        return f"{{workflow = {lua_quote(self.child_ref(name))}, params = {{{params}}}}}"

    def inline_item(self, node, line, captures):
        """A thunk with a body of its own, `() => { ...; return agent(...) }` or `async () => ...`, as one fan-out item of
        a child bundle made for it: the body runs in the child as a helper's does. What it may read is the helper's
        rule: the parameters of the `map` callback that made it (`captures`, passed as data), `args`, and the top-level
        functions and constants a child can declare again. Any other name of the enclosing code is reported."""
        body = node["body"] if node["k"] == "fnexpr" or node["kind"] == "block" else \
            [{"k": "return", "expr": node["body"], "line": node["line"]}]
        spec = self.inline_specs.get(id(node))
        if spec is None:
            free = free_names(body)
            passed = [name for name in free if name in captures]
            tops = []
            good = self.fan_out_check(body, line)
            for name in free:
                if name in captures or name == "args":
                    continue
                if name in self.top_decls and self.resolves_to_top(name):
                    tops.append(name)
                elif self.lookup(name):
                    self.problem("parallel_item_free_variable:" + name, node["line"])
                    good = False
            mutated = mutated_names(body)
            for name in passed:
                if name in mutated:
                    # A copy would change where JavaScript changes the one value every item shares.
                    self.problem("parallel_item_changes_variable:" + name, node["line"])
                    good = False
            decls = self.child_closure(tops, "parallel_item_free_variable", line)
            count = len([c for c in self.child_specs.values() if c["kind"] == "inline"]) + 1
            name = self.child_name(f"item-{count}", line)
            spec = {"kind": "inline", "body": body, "captures": passed, "decls": decls, "name": name,
                    "ok": good and decls is not None, "line": line}
            self.inline_specs[id(node)] = spec
            self.child_specs[name] = spec
            self.children.append(name)
        params = ", ".join(f"[{lua_quote(name)}] = {lua_name(name)}" for name in spec["captures"])
        return f"{{workflow = {lua_quote(self.child_ref(spec['name']))}, params = {{{params}}}}}"

    def fan_out_list(self, node, line):
        if node["k"] == "array":
            return "{" + ", ".join(self.fan_out_item(item, line) for item in node["items"]) + "}"
        arrow = node["args"][0]
        if self.refs_taint(node["callee"]["obj"]):
            self.tainted.update(pattern_names_list(arrow["params"]))
        captures = pattern_names_list(arrow["params"])
        callback = self.function_text(arrow["params"],
                                      lambda: self.emit(f"return {self.fan_out_item(arrow['body'], line, captures)}"))
        return f"{self.use('js_map')}({self.expr(node['callee']['obj'])}, {callback})"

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
    if pattern[0] == "arr":
        return [name for name in pattern[1] if name is not None]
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


def free_names(node):
    """The names a function or expression reads and does not declare itself. Declarations anywhere inside count for
    the whole tree, which can only miss a name; the child's own translation reports a name it then lacks."""
    refs = []
    bound = set()

    def walk(n):
        if isinstance(n, dict):
            k = n.get("k")
            if k == "id":
                refs.append(n["name"])
            elif k in ("arrow", "fnexpr", "fundecl"):
                bound.update(pattern_names_list(n["params"]))
                if k == "fundecl":
                    bound.add(n["name"])
            elif k == "var":
                for pattern, _ in n["decls"]:
                    bound.update(pattern_names(pattern))
            elif k == "forof":
                bound.update(pattern_names(n["pattern"]))
            elif k == "try" and n["param"] is not None:
                bound.update(pattern_names(n["param"]))
            for value in n.values():
                walk(value)
        elif isinstance(n, (list, tuple)):
            for value in n:
                walk(value)

    walk(node)
    return list(dict.fromkeys(name for name in refs if name not in bound))


def mutated_names(tree):
    """The names that an assignment, an update or an in-place method (`push`, `sort`, a Set's `add`) changes."""
    found = set()

    def walk(n):
        if isinstance(n, dict):
            k = n.get("k")
            if k in ("assign", "update"):
                root = path_root(n["target"]) if n["target"]["k"] in ("id", "member", "index") else None
                if root:
                    found.add(root)
            elif k == "call" and n["callee"]["k"] == "member" and n["callee"]["name"] in ("push", "sort", "add"):
                root = path_root(n["callee"]["obj"]) if n["callee"]["obj"]["k"] in ("id", "member", "index") else None
                if root:
                    found.add(root)
            for value in n.values():
                walk(value)
        elif isinstance(n, (list, tuple)):
            for value in n:
                walk(value)

    walk(tree)
    return found


def kebab(name):
    """`reviewFile` and `review_file` as `review-file`: a child bundle's name part."""
    text = re.sub(r"([a-z0-9])([A-Z])", r"\1-\2", name.replace("$", ""))
    text = re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")
    return text or "helper"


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


def contains_kind(node, kind):
    """Whether the tree has a node of `kind`."""
    if isinstance(node, dict):
        if node.get("k") == kind:
            return True
        return any(contains_kind(v, kind) for v in node.values())
    if isinstance(node, (list, tuple)):
        return any(contains_kind(v, kind) for v in node)
    return False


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


# --- Codex schemas ------------------------------------------------------------------------------------------------------
# The host refuses a Codex call whose schema is outside the strict subset (`strict_schema_violation` in
# src/capabilities/agent_contract.cpp). `strict_violation` is the same rule; the two are kept in step by the vectors in
# src/host/testdata/strict-schema-vectors.json, which the tests of both read.

def pointer_step(base, token):
    """`base` with one more JSON pointer token (RFC 6901: `~` is `~0`, `/` is `~1`)."""
    return base + "/" + str(token).replace("~", "~0").replace("/", "~1")


def names_object(node):
    """Whether a schema node describes an object: its `type` is or lists `object`, or it has no `type` and has `properties`."""
    kind = node.get("type")
    if "type" not in node:
        return "properties" in node
    if kind == "object":
        return True
    return isinstance(kind, list) and "object" in kind


def strict_violation(node, at="", root=True):
    """The JSON pointer of the first place under `node` (at pointer `at`) that is outside the strict subset, or None."""
    if not isinstance(node, dict):
        return at
    for key in node:
        if key not in STRICT_KEYWORDS:
            return pointer_step(at, key)
    if "const" in node and "type" not in node:
        return pointer_step(at, "type")
    is_object = names_object(node)
    if root and (not is_object or node.get("type") != "object"):
        return pointer_step(at, "type")
    if is_object:
        fields = node.get("properties")
        if "properties" in node and not isinstance(fields, dict):
            return pointer_step(at, "properties")
        if node.get("additionalProperties", None) is not False:
            return pointer_step(at, "additionalProperties")
        listed = []
        if "required" in node:
            required = node["required"]
            if not isinstance(required, list) or not all(isinstance(name, str) for name in required):
                return pointer_step(at, "required")
            listed = required
        if fields:
            if any(name not in listed for name in fields):
                return pointer_step(at, "required")
            base = pointer_step(at, "properties")
            for name, child in fields.items():
                found = strict_violation(child, pointer_step(base, name), False)
                if found is not None:
                    return found
    if "items" in node:
        found = strict_violation(node["items"], pointer_step(at, "items"), False)
        if found is not None:
            return found
    if "anyOf" in node:
        branches = node["anyOf"]
        if not isinstance(branches, list) or not branches:
            return pointer_step(at, "anyOf")
        base = pointer_step(at, "anyOf")
        for index, branch in enumerate(branches):
            found = strict_violation(branch, pointer_step(base, index), False)
            if found is not None:
                return found
    if "$defs" in node:
        entries = node["$defs"]
        if not isinstance(entries, dict):
            return pointer_step(at, "$defs")
        base = pointer_step(at, "$defs")
        for name, child in entries.items():
            found = strict_violation(child, pointer_step(base, name), False)
            if found is not None:
                return found
    return None


def make_strict(node):
    """`node` with `additionalProperties: false` and every property in `required` on each object schema, and whether
    anything changed. The strict form only narrows the schema. Only the places `strict_violation` walks are changed,
    and a value it would refuse anyway (a `required` that is not a list of names, an `additionalProperties` that is a
    schema) is left as it is."""
    if not isinstance(node, dict):
        return node, False
    out = dict(node)
    changed = False
    if names_object(out):
        if "additionalProperties" not in out or out["additionalProperties"] is True:
            out["additionalProperties"] = False
            changed = True
        fields = out.get("properties")
        required = out.get("required", [])
        if isinstance(fields, dict) and fields and isinstance(required, list) \
                and all(isinstance(name, str) for name in required):
            missing = [name for name in fields if name not in required]
            if missing:
                out["required"] = list(required) + missing
                changed = True
        if isinstance(fields, dict):
            made = {}
            for name, child in fields.items():
                made[name], was = make_strict(child)
                changed = changed or was
            out["properties"] = made
    if "items" in out:
        out["items"], was = make_strict(out["items"])
        changed = changed or was
    if isinstance(out.get("anyOf"), list):
        branches = [make_strict(branch) for branch in out["anyOf"]]
        out["anyOf"] = [branch for branch, _ in branches]
        changed = changed or any(was for _, was in branches)
    if isinstance(out.get("$defs"), dict):
        entries = {name: make_strict(child) for name, child in out["$defs"].items()}
        out["$defs"] = {name: child for name, (child, _) in entries.items()}
        changed = changed or any(was for _, was in entries.values())
    return out, changed


def minified_size(value):
    """The bytes of `value` as compact JSON, which is how the host measures a schema."""
    return len(json.dumps(value, separators=(",", ":"), ensure_ascii=False).encode("utf-8"))


def json_node(value, line):
    """A syntax node for the JSON value `value`, as the parser would have made it."""
    if value is None:
        return {"k": "null", "line": line}
    if isinstance(value, bool):
        return {"k": "bool", "value": value, "line": line}
    if isinstance(value, (int, float)):
        node = {"k": "num", "text": repr(abs(value)) if isinstance(value, float) else str(abs(value)), "line": line}
        return {"k": "unary", "op": "-", "e": node, "line": line} if value < 0 else node
    if isinstance(value, str):
        return {"k": "str", "value": value, "line": line}
    if isinstance(value, list):
        return {"k": "array", "items": [json_node(item, line) for item in value], "line": line}
    return {"k": "object", "props": [("prop", key, json_node(item, line), line) for key, item in value.items()],
            "line": line}


# --- Assembly -----------------------------------------------------------------------------------------------------------

def named(items):
    """A `(construct, line)` list with safe names, without repeats."""
    return list(dict.fromkeys((safe_name(construct), line) for construct, line in items))


def header_lines(meta, meaning, script_sha256):
    description = header_text(meta.get("description") or "")
    lines = [
        "-- Generated by plugins/centurion/skills/author-workflow/translate/js2lua.py from a Claude Code",
        f"-- workflow script{': ' + description if description else ''}.",
        f"-- Script SHA-256: {script_sha256}",
        f"-- Translator version: {TRANSLATOR_VERSION}",
        "-- Do not edit by hand: change the script and translate it again.",
        "-- Install centurion-agent-call@5 (library/agent-call) beside this bundle when it calls parallel, and the",
        "-- child bundles the translator wrote beside it when it fans out to a helper or runs a pipeline.",
    ]
    names = list(dict.fromkeys(name for name, _ in meaning))
    if names:
        lines.append("-- Meaning changes from the script (read before install), names only:")
        lines.extend(wrap_names(names))
    return lines


def child_header(parent, what, meaning):
    """The header of a child bundle's main.lua: the parent's name passed the bundle-name rule, and the rest is fixed
    text and meaning-change names."""
    lines = [
        "-- Generated by plugins/centurion/skills/author-workflow/translate/js2lua.py: a child run of",
        f"-- {parent}, {header_text(what)}. Do not edit by hand: change the script and translate it again.",
        "-- Its input is {args, params} for a fan-out item and {args, item, index} for a pipeline item.",
    ]
    names = list(dict.fromkeys(name for name, _ in meaning))
    if names:
        lines.append("-- Meaning changes from the script (read before install), names only:")
        lines.extend(wrap_names(names))
    return lines


def wrap_names(names):
    rows = []
    row = "--"
    for name in names:
        if len(row) + len(name) + 2 > 118 and row != "--":
            rows.append(row)
            row = "--"
        row += (" " if row == "--" else ", ") + name
    rows.append(row)
    return rows


def prelude_names(translator, child):
    """The prelude helpers the translation used, with the ones they call."""
    needed = set()
    pending = list(translator.helpers)
    if child:
        pending.append("js_throw")
    elif translator.raising and set(pending) & set(SCRIPT_CHECK_HELPERS):
        pending.append("js_try")
    while pending:
        helper = pending.pop()
        if helper in needed:
            continue
        needed.add(helper)
        pending.extend(HELPERS[helper][0])
    return needed


def number_lua(value):
    """A number from the command line as Lua text: an integer when it is whole."""
    return str(int(value)) if float(value).is_integer() else repr(float(value))


def prelude_of(translator, child):
    """The prelude helpers the translation used, in a fixed order. In a child run a script-level check throws, so the
    item is null, where the parent's run ends."""
    needed = prelude_names(translator, child)
    out = []
    for helper in HELPER_ORDER:
        if helper in needed:
            text = HELPERS[helper][1]
            if child and helper in SCRIPT_CHECK_HELPERS:
                text = text.replace("wf.fail(", "js_throw(")
            elif translator.raising and helper in SCRIPT_CHECK_HELPERS:
                text = text.replace("wf.fail(", "js_raise(")
            out.append(text)
    return out


def assemble_main(translator, header, body, child=False):
    main = header + ["local wf = require(\"centurion.workflow\")"] + prelude_of(translator, child)
    if child:
        main += ["local js_input = json.decode(workflow.input())", "local args = js_input.args"]
    else:
        main += ["local args = json.decode(workflow.input())"]
    if "js_cost" in prelude_names(translator, child):
        # The parent's ceiling is the operator's; a child's is what its parent had left when it started the child.
        main.append("js_cost.ceiling = js_input.cost_left or 0" if child else
                    f"js_cost.ceiling = {number_lua(translator.max_run_usd)}")
    if translator.top_names:
        main.append("local " + ", ".join(translator.top_names))
    main.extend(body)
    return "\n".join(main) + "\n"


# The library child bundles a `wf.parallel` runs, by name and version: the engine refuses a child the manifest leaves out.
AGENT_CALL_REFERENCE = f"{AGENT_CALL_BUNDLE}@5"
AGENT_CALL_ISOLATED_REFERENCE = f"{AGENT_CALL_BUNDLE}@6"
# The most the manifest's purpose holds.
MAX_PURPOSE = 500


def taken_steps(translator, child):
    """The manifest's `steps` of a translated bundle: one for each kind of key its prelude helpers make. A phase's
    number is part of an agent's or a parallel's key, so those ids hold `*`. A step names its bundle when there is
    only one it can start."""
    needed = prelude_names(translator, child)
    steps = []

    def step(key, kind, bundles=()):
        entry = {"id": key, "kind": kind}
        if len(bundles) == 1:
            entry["bundle"] = next(iter(bundles))
        steps.append({**entry, "repeats": "each time"})

    if "js_agent" in needed:
        step("phase-*.agent", "model")
    if "js_parallel" in needed:
        step("phase-*.parallel", "child",
             [AGENT_CALL_REFERENCE] + ([AGENT_CALL_ISOLATED_REFERENCE] if translator.isolated_calls else []))
    if "js_fanout" in needed:
        kinds = {name: spec["kind"] == "pipeline" for name, spec in translator.child_specs.items()
                 if name in translator.child_files}
        for group, piped in (("fanout", False), ("pipeline", True)):
            bundles = [translator.child_ref(name) for name, pipeline in kinds.items() if pipeline == piped]
            if bundles:
                step(group, "child", bundles)
    return steps


def manifest_text(name, version, grants, purpose="", children=(), steps=()):
    manifest = {
        "schema_version": 2,
        "name": name,
        "version": version,
        "entry": "main.lua",
        "lua_version": "5.5",
        "engine_version": "lua-5.5-v11",
        "input_contract": {"schema_version": 1, "additional_properties": True, "required": {}},
        "authorized_principals": ["local"],
    }
    purpose = " ".join(purpose.split())[:MAX_PURPOSE]
    limits = grants[0]["limits"] if grants else {}
    writes = bool({"Edit", "Write"} & set(limits.get("tools", []))) or "commands" in limits
    manifest.update({
        "purpose": purpose if purpose and purpose != "TODO" else f"Translated from a workflow script: {name}.",
        "requires": [],
        "output_contract": {"required": {}},
        "needs": grants or [],
        "pools": {},
        "options": {},
        "steps": list(steps),
        "gates": [],
        "children": list(children),
        "effects": {"writes": ["the run's worktree"] if writes else [], "never": []},
        "slots": [],
    })
    return json.dumps(manifest, indent=2) + "\n"


def translate(src: str, name: str | None, version: int, repository: str | None, default_model: str | None = None,
              default_effort: str | None = None, strict: bool = False, default_vendor: str | None = None,
              command_prefixes: list | None = None, max_run_usd: float = DEFAULT_MAX_RUN_USD,
              isolated_worktrees: int = DEFAULT_ISOLATED_WORKTREES, read_dirs: list | None = None,
              script_sha256: str | None = None, allow_models: list | None = None):
    """Translate a script. Returns a dict: `problems` (construct, line), `meaning_changes` (name, line), and `files`
    (name to text) when there are no problems. With `strict`, a meaning change blocks like a problem.
    `default_vendor` is the vendor of a call that names none (Claude without it); `command_prefixes`, a list of argv
    prefixes, turns a call's `Bash` tool into commands under the grant; `read_dirs`, absolute real paths checked by
    `read_dir_error`, are directories every call may read and never write (the grant's `read_dirs`; a Codex call reads them through its
    permission profile).
    `script_sha256` is the hash of the script's bytes, written in the header; without it, the hash of `src`.
    `allow_models` is a list of (vendor, model) the grant allows besides the models the script names, for a start that
    chooses another model; the vendor must be one the script calls."""
    if script_sha256 is None:
        script_sha256 = hashlib.sha256(src.encode("utf-8")).hexdigest()
    problems: list = []
    try:
        program = parse(src, problems)
    except ParseError as error:
        return {"ok": False, "error": f"cannot read the script: {error} (line {error.line})", "problems": named(problems),
                "meaning_changes": []}
    except (ValueError, IndexError, RecursionError) as error:
        return {"ok": False, "error": f"cannot read the script: {type(error).__name__}", "problems": named(problems),
                "meaning_changes": []}
    translator = Translator(problems, repository, default_model, default_effort, default_vendor, command_prefixes,
                            name=name, version=version, max_run_usd=max_run_usd)
    read = args_read(program)
    body = translator.program(program)
    translator.finalize_children()
    translator.report_unreached_tries(program)
    meta = translator.meta or {}
    bundle_name = name or meta.get("name")
    if bundle_name and not BUNDLE_NAME_RE.match(bundle_name):
        problems.append(("invalid_bundle_name", 0))
    if translator.agent_calls or translator.parallel_calls:
        # Claude Code has no dollar ceiling: a run that reaches this one ends where the script would have gone on.
        translator.meaning_change("run_cost_ceiling", 0)
        # Claude Code goes on after a refused tool use; so does every translated call, and the refusals are listed.
        translator.meaning_change("refusals_not_fatal", 0)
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

    main_text = assemble_main(translator, header_lines(meta, meaning, script_sha256), body)
    grants = None
    calls = translator.agent_calls + translator.parallel_calls
    if calls:
        if repository is None:
            return {"ok": False, "error": "the script calls agent or parallel: pass --repository", "problems": [],
                    "meaning_changes": meaning}
        # agent.run's version 2 limits: each vendor used, with its models and efforts, and a
        # budget only when Claude is used.
        vendors = [vendor for vendor in VENDORS if vendor in translator.vendors]
        for vendor, model in allow_models or []:
            if vendor not in vendors:
                return {"ok": False, "error": f"--allow-model {vendor}={model}: the script has no call on {vendor}; "
                                              "choose the vendor with --default-vendor or a call's vendor option",
                        "problems": [], "meaning_changes": meaning}
            translator.models[vendor].add(model)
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
        if translator.isolated_calls:
            # Version 3's grant: a call with isolation runs in a worktree of its own, at most this many a run.
            limits["isolated_worktrees"] = isolated_worktrees
        if read_dirs:
            # Version 3's grant: directories the calls may read and never write.
            limits["read_dirs"] = list(read_dirs)
        grants = [{"capability": "agent.run", "limits": limits}]
    children = [translator.child_ref(name) for name in translator.children if name in translator.child_files]
    if "wf.parallel(" in main_text:
        children.append(AGENT_CALL_REFERENCE)
        if translator.isolated_calls:
            children.append(AGENT_CALL_ISOLATED_REFERENCE)
    files = {"bundle.json": manifest_text(bundle_name, version, grants, str(meta.get("description") or ""), children,
                                          taken_steps(translator, False)),
             "main.lua": main_text}
    return {
        "ok": True,
        "name": bundle_name,
        "children": {name: translator.child_files[name] for name in translator.children
                     if name in translator.child_files},
        "problems": [],
        "meaning_changes": meaning,
        "files": files,
        "agent_calls": translator.agent_calls,
        "parallel_calls": translator.parallel_calls,
        "args_read": read,
    }


def args_read(program) -> list:
    """The names the script reads of `args`, as `args.X` or `args['X']`, sorted and without repeats."""
    names = set()

    def walk(node):
        if isinstance(node, dict):
            obj = node.get("obj")
            if isinstance(obj, dict) and obj.get("k") == "id" and obj.get("name") == "args":
                if node.get("k") == "member":
                    names.add(node["name"])
                elif node.get("k") == "index" and isinstance(node.get("idx"), dict) and node["idx"].get("k") == "str":
                    names.add(node["idx"]["value"])
            for value in node.values():
                walk(value)
        elif isinstance(node, (list, tuple)):
            for value in node:
                walk(value)

    walk(program)
    return sorted(names)


def missing_args(read: list, given: dict) -> list:
    """The names in `read` that the run's input `given` lacks: the script reads them as undefined."""
    return [name for name in read if name not in given]


def option_error(args) -> str | None:
    """The first invalid command-line value, as a message, or None."""
    if args.default_model is not None and not MODEL_RE.match(args.default_model):
        return "--default-model must be 1 to 64 characters of A-Z, a-z, 0-9, '.', '_' and '-'"
    if args.default_effort is not None and args.default_effort not in EFFORTS:
        return "--default-effort must be one of " + ", ".join(EFFORTS)
    if args.default_vendor is not None and args.default_vendor not in VENDORS:
        return "--default-vendor must be one of " + ", ".join(VENDORS)
    if allow_models(args.allow_model) is None:
        return ("--allow-model must be VENDOR=MODEL: a vendor of " + ", ".join(VENDORS) + " and a model of 1 to 64 "
                "characters of A-Z, a-z, 0-9, '.', '_' and '-'")
    prefixes = command_prefixes(args.command_prefix)
    if prefixes is None:
        return (f"--command-prefix must be 1 to {MAX_COMMAND_PREFIXES} prefixes of 1 to {MAX_COMMAND_TOKENS} words, "
                "each 1 to 128 characters of A-Z, a-z, 0-9 and ._/=:@+-")
    if args.version is not None and args.version < 1:
        return "--version must be 1 or more"
    if not (0 < args.max_run_usd <= MAX_RUN_USD_LIMIT) or args.max_run_usd != args.max_run_usd:
        return f"--max-run-usd must be more than 0 and at most {MAX_RUN_USD_LIMIT}"
    if not 1 <= args.isolated_worktrees <= MAX_ISOLATED_WORKTREES:
        return f"--isolated-worktrees must be from 1 to {MAX_ISOLATED_WORKTREES}"
    if len(args.read_dir or []) > MAX_READ_DIRS:
        return f"--read-dir may be given at most {MAX_READ_DIRS} times"
    for value in args.read_dir or []:
        message = read_dir_error(value, args.repository)
        if message is not None:
            return message
    if args.run:
        if args.catalogue is not None or args.json or args.strict:
            return "--run takes one script, and no --catalogue, --json or --strict"
        if args.timeout < 1:
            return "--timeout must be 1 or more"
        try:
            if not isinstance(json.loads(args.input), dict):
                return "--input must be a JSON object"
        except ValueError:
            return "--input must be a JSON object"
    return None


def allow_models(values):
    """The `--allow-model` values as (vendor, model) pairs, without repeats and in their order, or None when one is not
    VENDOR=MODEL with a vendor the grant knows and a model the host accepts."""
    pairs = []
    for value in values or []:
        vendor, separator, model = value.partition("=")
        if not separator or vendor not in VENDORS or not MODEL_RE.match(model):
            return None
        if (vendor, model) not in pairs:
            pairs.append((vendor, model))
    return pairs


def read_dir_error(value, repository):
    """Why `value` cannot be a read directory, or None: it must be an absolute path to an existing directory, and
    neither inside the repository nor holding it, since the calls write in a worktree of the repository."""
    if not os.path.isabs(value):
        return f"--read-dir {value}: must be an absolute path"
    real = os.path.realpath(value)
    if not os.path.isdir(real):
        return f"--read-dir {value}: is not an existing directory"
    if real == "/":
        return f"--read-dir {value}: must not be the root directory"
    if repository:
        repo = os.path.realpath(repository)
        if os.path.commonpath([real, repo]) in (real, repo):
            return f"--read-dir {value}: must be apart from the repository, neither inside it nor holding it"
    return None


def codex_grant_note(manifest):
    """The line shown with a grant that names Codex: what a Codex call reads besides its worktree and the grant's own
    `read_dirs` (the tool folders, and the repository's git directory read-only), or None when the grant has no Codex."""
    for grant in manifest.get("needs") or []:
        if "codex" in grant.get("limits", {}).get("vendors", []):
            return ("  Codex calls also read, in every call: " + ", ".join(CODEX_TOOL_DIRECTORIES) +
                    "; and the repository's git directory, never writing it")
    return None


def read_dirs(values):
    """The `--read-dir` values as real paths, without repeats and in their order."""
    return list(dict.fromkeys(os.path.realpath(value) for value in values or []))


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
                           options.get("command_prefixes"), options.get("max_run_usd", DEFAULT_MAX_RUN_USD))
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


def children_dir(out: Path) -> Path:
    """Where the child bundles of the bundle in `out` go: beside it, never inside it, since every `.lua` file inside a
    bundle's folder is one of its modules."""
    return out.parent / (out.name + ".children")


def write_bundle(result, out: Path):
    """Writes a translation's files: `bundle.json` and `main.lua` in `out`, and each child bundle in its own folder of
    `<out>.children/`. Returns the child bundle folders, in the order they were made."""
    out.mkdir(parents=True, exist_ok=True)
    for filename, text in result["files"].items():
        (out / filename).write_text(text, encoding="utf-8")
    folders = []
    for name, files in result.get("children", {}).items():
        folder = children_dir(out) / name
        folder.mkdir(parents=True, exist_ok=True)
        for filename, text in files.items():
            (folder / filename).write_text(text, encoding="utf-8")
        folders.append(folder)
    return folders


def read_script(path):
    """The script's text, read as JavaScript reads line ends, and the SHA-256 of its bytes, which the bundle's header
    records."""
    data = Path(path).read_bytes()
    text = data.decode("utf-8").replace("\r\n", "\n").replace("\r", "\n")
    return text, hashlib.sha256(data).hexdigest()


def main(argv=None):
    parser = argparse.ArgumentParser(description="Translate a Claude Code workflow script into a Centurion bundle.")
    parser.add_argument("script", type=Path, nargs="?")
    parser.add_argument("--catalogue", type=Path, metavar="DIR",
                        help="translate every .js script under DIR into a temporary directory and print, per script, "
                             "translated or its unsupported constructs, and the totals per construct; installs nothing")
    parser.add_argument("--out", type=Path, help="bundle directory to write (only when nothing is unsupported)")
    parser.add_argument("--name", help="bundle name (default: meta.name)")
    parser.add_argument("--version", type=int, default=None,
                        help="the bundle version to write and, with --run, to install (it is refused when installed "
                             "with other text). Without it, a file is written as version 1 and --run installs the "
                             "first version that is new or unchanged: 1, 2, ...")
    parser.add_argument("--repository", help="absolute path of the repository the agent grant names")
    parser.add_argument("--default-model", help="the model for a call that names none (recorded as default_model:M)")
    parser.add_argument("--default-effort", help="the effort for a call that names none (recorded as default_effort:E)")
    parser.add_argument("--default-vendor", help="the vendor for a call that names none, claude (the default) or codex "
                                                 "(each Codex call is recorded as vendor:codex)")
    parser.add_argument("--allow-model", action="append", metavar="VENDOR=MODEL",
                        help="a model the grant allows besides the ones the script names, for a vendor the script "
                             "calls (claude or codex); repeatable. The grant is shown before --run installs anything")
    parser.add_argument("--command-prefix", action="append", metavar="PREFIX",
                        help="a command a call with the Bash tool may run, as words (\"make test\"); repeatable. "
                             "Bash becomes commands under the grant (recorded as commands_prefixes)")
    parser.add_argument("--strict", action="store_true", help="a meaning change blocks the bundle like an unsupported construct")
    parser.add_argument("--json", action="store_true", help="print the report as JSON")
    parser.add_argument("--max-run-usd", type=float, default=DEFAULT_MAX_RUN_USD, metavar="USD",
                        help="the run cost ceiling the bundle enforces: once its calls' recorded cost reaches it, no "
                             f"further call starts and the run ends with run_cost_ceiling (default {DEFAULT_MAX_RUN_USD})")
    parser.add_argument("--read-dir", action="append", metavar="PATH",
                        help="a directory beside the repository that every call may read (Claude: Read, Grep, Glob) and "
                             "never write or run commands in; repeatable, at most "
                             f"{MAX_READ_DIRS}. Absolute and existing; the grant's read_dirs, shown before the run")
    parser.add_argument("--isolated-worktrees", type=int, default=DEFAULT_ISOLATED_WORKTREES, metavar="N",
                        help="how many worktrees of their own the calls with isolation: 'worktree' may make in one run, "
                             f"1 to {MAX_ISOLATED_WORKTREES} (default {DEFAULT_ISOLATED_WORKTREES}); written into the "
                             "grant only when the script isolates a call")
    run = parser.add_argument_group("paste and run (--run)")
    run.add_argument("--run", action="store_true",
                     help="translate, print the grant and the meaning changes, install the bundle, its child bundles "
                          "and centurion-agent-call@5 and @6, start it with the delivery profile and wait until it settles")
    run.add_argument("--input", default="{}", help="the run's input JSON, the script's args (default: {})")
    run.add_argument("--centurion", type=Path, help="the centurion binary (default: $CENTURION_BIN, centurion on the "
                                                    "PATH, then <home>/bin/centurion)")
    run.add_argument("--database", type=Path, help="the database centurion uses (default: centurion's own)")
    run.add_argument("--local", action="store_true", help="run in the centurion process, not through centuriond")
    run.add_argument("--timeout", type=int, default=RUN_TIMEOUT_SECONDS, metavar="SECONDS",
                     help=f"how long to wait for the run (default {RUN_TIMEOUT_SECONDS}, the delivery profile's deadline)")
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
    if args.run:
        return main_run(args)
    try:
        src, sha256 = read_script(args.script)
    except (OSError, UnicodeDecodeError) as error:
        print(f"error: cannot read {args.script}: {type(error).__name__}")
        return 1
    result = translate(src, args.name, args.version or 1, args.repository, args.default_model, args.default_effort,
                       args.strict, args.default_vendor, command_prefixes(args.command_prefix), args.max_run_usd,
                       args.isolated_worktrees, read_dirs(args.read_dir), sha256, allow_models(args.allow_model))
    problems = [{"construct": c, "line": l} for c, l in result.get("problems", [])]
    meaning = [{"construct": c, "line": l} for c, l in result.get("meaning_changes", [])]
    blocked = bool(result.get("blocked_by_strict"))
    report = {"script": str(args.script), "ok": result["ok"], "error": result.get("error"),
              "unsupported": problems, "meaning_changes": meaning, "blocked_by_strict": blocked, "bundle": None,
              "agent_calls": result.get("agent_calls", 0), "parallel_calls": result.get("parallel_calls", 0)}
    report["children"] = []
    if result["ok"] and args.out is not None:
        report["children"] = [str(folder) for folder in write_bundle(result, args.out)]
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
            for name in result.get("children", {}):
                folder = children_dir(args.out) / name if args.out is not None else None
                print(f"child bundle {name}" + (f" in {folder}" if folder else ""))
    if result.get("error") and not problems:
        return 1
    if problems or blocked:
        return 2
    return 0


# How long `--run` waits for its run when the operator names nothing: the delivery profile's run deadline.
RUN_TIMEOUT_SECONDS = 24 * 60 * 60
# The child bundle a library `parallel` runs, beside this translator in a checkout and in an install.
AGENT_CALL_LIBRARY = Path(__file__).resolve().parent.parent / "library" / "agent-call"
# Its version 3, which a parallel with an isolated item runs.
AGENT_CALL_LIBRARY_V3 = Path(__file__).resolve().parent.parent / "library" / "agent-call-v3"


def centurion_binary(args):
    """The centurion binary `--run` calls: `--centurion`, else `$CENTURION_BIN`, else `centurion` on the PATH, else the
    one in Centurion's home (`$CENTURION_HOME`, else `~/.centurion`)."""
    if args.centurion is not None:
        return args.centurion
    if os.environ.get("CENTURION_BIN"):
        return Path(os.environ["CENTURION_BIN"])
    found = shutil.which("centurion")
    if found:
        return Path(found)
    home = Path(os.environ.get("CENTURION_HOME") or Path.home() / ".centurion")
    return home / "bin" / "centurion"


def main_run(args):
    """`--run`: translate, show the grant and the meaning changes, install, start with the delivery profile, wait.
    Without `--version` the bundle is installed at the first version that is new or unchanged (see `install_bundles`).
    The run is started under a fresh idempotency key without waiting, so its id is printed before it is waited on; the
    second start with the same key attaches to that run. Exit 0 when the run completed, centurion's exit code when it
    did not, 1 when a step before the start failed, and 2 when the script does not translate."""
    try:
        src, sha256 = read_script(args.script)
    except (OSError, UnicodeDecodeError) as error:
        print(f"error: cannot read {args.script}: {type(error).__name__}")
        return 1

    def translated(version):
        return translate(src, args.name, version, args.repository, args.default_model, args.default_effort,
                         False, args.default_vendor, command_prefixes(args.command_prefix), args.max_run_usd,
                         args.isolated_worktrees, read_dirs(args.read_dir), sha256, allow_models(args.allow_model))

    result = translated(args.version or 1)
    if not result["ok"]:
        if result.get("error"):
            print(f"error: {result['error']}")
        for construct, line in result.get("problems", []):
            print(f"unsupported: {construct}" + (f" (line {line})" if line else ""))
        return 1 if result.get("error") and not result.get("problems") else 2
    binary = centurion_binary(args)
    if not binary.exists():
        print(f"error: no centurion binary at {binary}: pass --centurion")
        return 1
    manifest = json.loads(result["files"]["bundle.json"])
    print("grant (read it before the run starts):")
    for grant in manifest.get("needs", []):
        print(f"  {grant['capability']}: {json.dumps(grant['limits'], sort_keys=True)}")
    note = codex_grant_note(manifest)
    if note:
        print(note)
    print(f"run cost ceiling: {number_lua(args.max_run_usd)} USD")
    for construct, line in result["meaning_changes"]:
        print(f"meaning change: {construct}" + (f" (line {line})" if line else ""))
    missing = missing_args(result.get("args_read", []), json.loads(args.input))
    if missing:
        # As in JavaScript, the script reads each as undefined (nil here); the run starts all the same.
        print("warning: the script reads " + ", ".join("args." + header_text(name) for name in missing) +
              ", which --input does not give: each is undefined when the script reads it")
    sys.stdout.flush()

    base = [str(binary)] + (["--database", str(args.database)] if args.database is not None else [])
    local = ["--local"] if args.local else []

    def centurion(*words):
        return subprocess.run(base + list(words), capture_output=True, text=True, check=False)

    with tempfile.TemporaryDirectory(prefix="js2lua-run-") as scratch:
        out = args.out if args.out is not None else Path(scratch) / "bundle"
        version = install_bundles(args, translated, centurion, out)
        if version is None:
            return 1
    key = "js2lua-" + uuid.uuid4().hex
    ref = f"{result['name']}@{version}"
    started = centurion("delivery", "start", ref, "--input", args.input, "--key", key, *local)
    if started.returncode != 0 or not started.stdout.strip():
        print(f"error: delivery start failed: {started.stdout.strip()} {started.stderr.strip()}")
        return 1
    print("run: " + started.stdout.split()[0])
    # A run that needs an unlisted folder or program waits for the person, who is told before the wait here.
    held = started.stdout.split()[0]
    if f"run {held} waits for your approval" in started.stderr:
        print("approval needed: in a terminal of your own, run " + shlex.join(base + ["gate", "approve", held]))
    sys.stdout.flush()
    waited = centurion("delivery", "start", ref, "--input", args.input, "--key", key, "--wait", "--timeout",
                       str(args.timeout), *local)
    print(waited.stdout.rstrip())
    for line in waited.stderr.splitlines():
        if line.startswith("error"):
            print(line)
    return waited.returncode


def install_bundles(args, translated, centurion, out):
    """Installs the library bundles, then the translation's child bundles and the bundle, and returns the version.

    With `--version N` that version is installed, and a bundle already installed with other text is an error. Without
    it the walk tries version 1, 2, ... and stops at the first whose bundles are all `installed` (new) or `unchanged`
    (the same text): an unchanged script reuses its version, a changed one gets the next free one, and a script
    changed back reuses the older one. A bundle installed with other text moves the walk to the next version. The
    answers of a version are printed only when it is accepted; a child bundle installed at a version the walk then gave
    up stays installed and is named in a note. Prints the error and returns None when an install fails for another
    reason."""
    for folder in [AGENT_CALL_LIBRARY, AGENT_CALL_LIBRARY_V3]:
        status, text = install_one(centurion, folder)
        if status != "ok":
            print(f"error: bundle install {folder.name} failed: {text}")
            return None
        print(text)
    pinned = args.version is not None
    left = []  # (version, name) of child bundles this walk installed at a version it then gave up
    for version in ([args.version] if pinned else range(1, MAX_VERSION_TRIES + 1)):
        result = translated(version)
        answers = []  # printed only for the version that is accepted
        names = []
        for folder in write_bundle(result, out) + [out]:
            status, text = install_one(centurion, folder)
            if status != "ok":
                break
            answers.append(text)
            if folder != out and text.startswith("installed "):
                names.append(folder.name)
        else:
            for text in answers:
                print(text)
            for given_up, name in left:
                print(f"note: child bundle {name}@{given_up} was installed before the walk found the bundle's version "
                      f"{given_up} taken; nothing uses it and it is left installed")
            print(f"bundle: {result['name']}@{version}")
            for name in result["children"]:
                print(f"child bundle: {name}@{version} (holds the bundle's grant)")
            return version
        if status == "conflict" and not pinned:
            left.extend((version, name) for name in names)
            continue
        print(f"error: bundle install {folder.name} failed: {text}")
        if status == "conflict":
            print("  a bundle of this name and version is installed with other text: pass --version "
                  f"{version + 1} (or a later one), or leave --version out")
        return None
    print(f"error: no version of the bundle up to {MAX_VERSION_TRIES} is new or unchanged")
    return None


def install_one(centurion, folder):
    """Installs one bundle folder: ("ok", centurion's answer), ("conflict", the reason) when a bundle of that name and
    version is installed with other text, or ("error", the reason)."""
    installed = centurion("bundle", "install", str(folder))
    if installed.returncode == 0:
        return "ok", installed.stdout.strip()
    reason = f"{installed.stdout.strip()} {installed.stderr.strip()}".strip()
    return ("conflict" if "redefined" in installed.stderr else "error"), reason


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
               "command_prefixes": command_prefixes(args.command_prefix), "max_run_usd": args.max_run_usd}
    with tempfile.TemporaryDirectory(prefix="js2lua-catalogue-") as out_root:
        report = catalogue(args.catalogue, options, Path(out_root))
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print_catalogue(report)
    return 0


if __name__ == "__main__":
    sys.exit(main())
