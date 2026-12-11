#!/usr/bin/env python3
"""Check the boundary between centurion-engine and Centurion, the application layer.

The owner's rule (ADR-0084, ADR-0093, ADR-0094): the engine carries ids and opaque payloads only, and
Centurion's application data lives in Centurion's own store. Three classes of finding enforce it:

  store       src/store and migrations/ name ATTACH, the engine's migrator (`engine::migrate`,
              `engine::store::migrate`, `import centurion.engine.store;`) or an engine table, so the store would
              read or change the engine's file.
  vocabulary  a registration the engine sees (an activity, a capability, a signal, a bundle or module name, an
              interaction's type or prompt, an activity-key template) contains plan, spec, comment, annotation,
              model, prompt, token or tool. The registrations are the strings in the host's and the daemon's C++
              (src/host and src/daemon: host.cpp and the capability files), the registration constants and workflow-call literals in lua/workflow.lua, and
              the activity-key templates (`"phase-" .. n .. ".name-" .. m`) in lua/*.lua. One signal name
              (ADR-0102 section 3, `spec.ready`) and one capability name (ADR-0102 section 4, `spec.review`) are
              accepted by name until the owner rules.
  delivery    a key or a name the engine stores for the delivery chain contains one of those words: the key (first
              argument) of each activity, record, child-group, interaction, receive or signal call and each child
              group name in plugins/centurion/delivery/**/main.lua and lua/delivery.lua, their `*_ACTIVITY`, `*_BUNDLE`,
              `*_SIGNAL` and `*_PREFIX` constants, and the bundle names (`centurion-delivery-*`, in the code and in
              each bundle.json). Two bundle names are accepted by name (ADR-0094 open point 10, the owner's call).
  cmds        src/cmds parses the gate marker `[gate ` or reads a signal payload (steering notes are read from the
              store, never from a payload).

Usage:
  scripts/check-boundary.py [--root DIR]    check a checkout (default: this one); exit 1 on a finding
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

FORBIDDEN_WORDS = ("plan", "spec", "comment", "annotation", "model", "prompt", "token", "tool")

# Engine tables, for a checkout whose engine submodule is absent. The check also reads every `CREATE TABLE` of the
# engine's own migrations when `extern/centurion-engine` is present, so a table a pin bump adds is caught.
FALLBACK_ENGINE_TABLES = (
    "workflow_runs", "workflow_events", "workflow_signals", "workflow_signal_waits", "workflow_definitions",
    "workflow_bundles", "workflow_child_groups", "workflow_child_items", "activities", "activity_attempts",
    "activity_contracts", "activity_effect_records", "capability_calls", "interactions", "durable_timers",
    "run_owners", "run_control_outcomes", "engine_requests", "run_capability_grants", "_engine_migrations",
)

STORE_FORBIDDEN = (
    ("ATTACH", re.compile(r"\b(?:ATTACH|DETACH)\b", re.IGNORECASE)),
    ("engine::migrate", re.compile(r"engine::(?:store::)?migrate\b")),
    ("an import of the engine's store module", re.compile(r"\bimport\s+centurion\.engine\.store\s*;")),
)


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def source_files(directory: Path, suffixes: tuple[str, ...], skip_tests: bool = False) -> list[Path]:
    if not directory.is_dir():
        return []
    found = []
    for path in sorted(directory.rglob("*")):
        if not path.is_file() or path.suffix not in suffixes:
            continue
        if skip_tests and (path.name.endswith(".t.cpp") or "testdata" in path.parts):
            continue
        found.append(path)
    return found


def lines_matching(path: Path, pattern: re.Pattern[str]):
    for number, line in enumerate(read(path).splitlines(), 1):
        match = pattern.search(line)
        if match:
            yield number, match


def engine_tables(root: Path) -> set[str]:
    tables = set(FALLBACK_ENGINE_TABLES)
    migrations = root / "extern" / "centurion-engine" / "migrations"
    if migrations.is_dir():
        for path in migrations.glob("*.up.sql"):
            for name in re.findall(r"create\s+table\s+(?:if\s+not\s+exists\s+)?(\w+)", read(path), re.IGNORECASE):
                if not name.endswith("_rebuilt"):
                    tables.add(name)
    return tables


def check_store(root: Path) -> list[str]:
    findings = []
    files = source_files(root / "src" / "store", (".cpp", ".cppm"), skip_tests=True)
    files += source_files(root / "migrations", (".sql",))
    names = sorted(engine_tables(root), key=len, reverse=True)
    table_pattern = re.compile(r"\b(" + "|".join(map(re.escape, names)) + r")\b", re.IGNORECASE)
    for path in files:
        rel = path.relative_to(root)
        for label, pattern in STORE_FORBIDDEN:
            for number, _ in lines_matching(path, pattern):
                findings.append(f"store\t{rel}:{number}\tnames {label}")
        for number, match in lines_matching(path, table_pattern):
            findings.append(f"store\t{rel}:{number}\tnames the engine table {match.group(1)}")
    return findings


def forbidden_in(text: str) -> list[str]:
    """The forbidden words in a registration string, as whole words (a plural counts) split on punctuation."""
    found = []
    for token in re.split(r"[^A-Za-z0-9]+", text):
        word = token.lower()
        for banned in FORBIDDEN_WORDS:
            if word in (banned, banned + "s") and banned not in found:
                found.append(banned)
    return found


HOST_STRINGS = (
    re.compile(r"\.(?:namespace_|name_)\s*=\s*\"([^\"]*)\""),
    re.compile(r"capability\.call\(\"([^\"]*)\""),
    re.compile(r"capability_\s*==\s*\"([^\"]*)\""),
    re.compile(r"(?:capability_name|implementation)\s*=\s*\"([^\"]*)\""),
    re.compile(r"\b\w*_module\s*=\s*std::string_view\{\"([^\"]*)\"\}"),
)

LUA_CONSTANT = re.compile(r"^\s*(?:local\s+)?(?:(?:wf|delivery)\.)?[A-Z][A-Z0-9_]*(?:ACTIVITY|BUNDLE|SIGNAL|PREFIX)\s*=\s*\"([^\"]*)\"")
LUA_CALL = re.compile(r"\bworkflow\.(?:interact|receive|signal|try_activity|activity|child\w*|require)\b")
LUA_LITERAL = re.compile(r"\"([^\"]*)\"")
# An activity-key template: a line that builds a key from the literal "phase-" and further literals such as ".gate-".
LUA_KEY_TEMPLATE = re.compile(r"\"phase-\"")


def strip_lua_comment(line: str) -> str:
    """The code of a Lua line: everything before a `--` that is not inside a double-quoted string."""
    quoted = False
    for index, char in enumerate(line):
        if char == '"' and (index == 0 or line[index - 1] != "\\"):
            quoted = not quoted
        elif char == "-" and not quoted and line.startswith("--", index):
            return line[:index]
    return line


# ADR-0102 section 3 names the signal a ready verdict travels in `spec.ready`, and section 4 the capability a reviewer
# workflow acts through `spec.review`: registrations that hold a boundary word, accepted by name until the owner rules, as
# the two bundle names below are.
ACCEPTED_SIGNAL_NAMES = ("spec.ready", "spec.review")


def check_vocabulary(root: Path) -> list[str]:
    findings = []

    def flag(rel: Path, number: int, value: str) -> None:
        if value in ACCEPTED_SIGNAL_NAMES:
            return
        for word in forbidden_in(value):
            findings.append(f"vocabulary\t{rel}:{number}\tthe registration \"{value}\" contains \"{word}\"")

    host_files = source_files(root / "src" / "host", (".cpp", ".cppm"), skip_tests=True)
    host_files += source_files(root / "src" / "daemon", (".cpp", ".cppm"), skip_tests=True)
    for path in host_files:
        for number, line in enumerate(read(path).splitlines(), 1):
            for pattern in HOST_STRINGS:
                for value in pattern.findall(line):
                    flag(path.relative_to(root), number, value)
    workflow = root / "lua" / "workflow.lua"
    if workflow.is_file():
        for number, line in enumerate(read(workflow).splitlines(), 1):
            code = strip_lua_comment(line)
            constant = LUA_CONSTANT.match(code)
            if constant:
                flag(workflow.relative_to(root), number, constant.group(1))
            if LUA_CALL.search(code):
                for value in LUA_LITERAL.findall(code):
                    flag(workflow.relative_to(root), number, value)
    for path in source_files(root / "lua", (".lua",)):
        for number, line in enumerate(read(path).splitlines(), 1):
            code = strip_lua_comment(line)
            if LUA_KEY_TEMPLATE.search(code):
                for value in LUA_LITERAL.findall(code):
                    flag(path.relative_to(root), number, value)
    return findings


CMDS_GATE_MARKER = re.compile(r"\[gate ")
CMDS_PAYLOAD_READ = re.compile(r"\bpayload_json_\b(?!\s*=(?!=))|[\"']payload[\"']")


# The delivery bundles' keys and names. `delivery.PLAN_BUNDLE`-style constants are the same shape as workflow.lua's, and the
# conductor's keys are the first argument of the calls below or the `group` it passes to workflow.children.
DELIVERY_KEY_CALL = re.compile(
    r"(?<![\w.])(?:call|record|workflow\.(?:try_activity|activity|children|child_result|interact|receive|signal))\(")
DELIVERY_GROUP = re.compile(r"^\s*(?:local\s+)?group\s*=")
DELIVERY_BUNDLE_NAME = re.compile(r"^centurion-delivery-([a-z]+)(?:@\d+)?$")
# ADR-0094 open point 10: bundle names that hold a boundary word, accepted until the owner rules.
ACCEPTED_BUNDLE_NAMES = ("centurion-delivery-spec", "centurion-delivery-plan")


def first_argument(code: str, start: int) -> str:
    """The text of the first argument of the call whose `(` ends just before @p start: up to a top-level comma."""
    depth, quoted = 0, False
    for index in range(start, len(code)):
        char = code[index]
        if char == '"' and (index == 0 or code[index - 1] != "\\"):
            quoted = not quoted
        elif quoted:
            continue
        elif char in "({[":
            depth += 1
        elif char in ")}]":
            if depth == 0:
                return code[start:index]
            depth -= 1
        elif char == "," and depth == 0:
            return code[start:index]
    return code[start:]


def delivery_names(code: str) -> list[str]:
    """The keys and names the engine stores that one line of a delivery bundle writes."""
    names = []
    constant = LUA_CONSTANT.match(code)
    if constant:
        names.append(constant.group(1))
    for call in DELIVERY_KEY_CALL.finditer(code):
        names += LUA_LITERAL.findall(first_argument(code, call.end()))
    if DELIVERY_GROUP.match(code):
        names += LUA_LITERAL.findall(code)
    for literal in LUA_LITERAL.findall(code):
        if DELIVERY_BUNDLE_NAME.match(literal):
            names.append(literal)
    return list(dict.fromkeys(names))


def check_delivery(root: Path) -> list[str]:
    findings = []

    def flag(rel: Path, number: int, value: str) -> None:
        named = DELIVERY_BUNDLE_NAME.match(value)
        if named and value.split("@")[0] in ACCEPTED_BUNDLE_NAMES:
            return
        for word in forbidden_in(value):
            findings.append(f"delivery\t{rel}:{number}\tthe key or name \"{value}\" contains \"{word}\"")

    files = source_files(root / "plugins" / "centurion" / "delivery", (".lua",))
    library = root / "lua" / "delivery.lua"
    if library.is_file():
        files.append(library)
    for path in files:
        for number, line in enumerate(read(path).splitlines(), 1):
            for value in delivery_names(strip_lua_comment(line)):
                flag(path.relative_to(root), number, value)
    for path in sorted((root / "plugins" / "centurion" / "delivery").glob("*/bundle.json")):
        try:
            name = json.loads(read(path)).get("name")
        except (ValueError, AttributeError):
            continue
        if isinstance(name, str):
            flag(path.relative_to(root), 1, name)
    return findings


def check_cmds(root: Path) -> list[str]:
    findings = []
    for path in source_files(root / "src" / "cmds", (".cpp", ".cppm"), skip_tests=True):
        rel = path.relative_to(root)
        for number, _ in lines_matching(path, CMDS_GATE_MARKER):
            findings.append(f"cmds\t{rel}:{number}\tmentions the gate prompt marker `[gate `")
        for number, _ in lines_matching(path, CMDS_PAYLOAD_READ):
            findings.append(f"cmds\t{rel}:{number}\treads a signal payload")
    return findings


def check(root: Path) -> list[str]:
    return check_store(root) + check_vocabulary(root) + check_delivery(root) + check_cmds(root)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    arguments = parser.parse_args(argv)
    findings = check(arguments.root)
    for finding in findings:
        print(finding)
    if findings:
        print(f"boundary: {len(findings)} finding(s)", file=sys.stderr)
        return 1
    print("boundary: the store, the registrations and the commands keep the engine boundary")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
