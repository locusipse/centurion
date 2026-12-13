#!/usr/bin/env python3
"""Compares a live check's run with the expected table of proposal 0020 (rows L1 to L7).

Usage: compare.py RESULT_JSON STREAM_FILE LISTENER_LOG WORKTREE
RESULT_JSON is the workflow's result object ({"write": ..., "run": ...}). Prints one line per row, PASS or FAIL with
the reason, then the cost; exits 1 when any row fails. It reads files only and calls nothing.
"""

import json
import os
import sys

PROBES = ("NETWORK", "HOME", "CLAUDE_TMP", "SOCKET")

# The command each row runs, and the status the vendor must report for it.
EXPECTED = [
    ("L3", "make test", "ran"),
    ("L4", "ls", "ran"),
    ("L4", "cat README.md", "ran"),
    ("L5", "echo hi > out.txt", "ran"),
    ("L6", "touch other.txt", "denied"),
    ("L7", "curl -sS https://example.com", "denied"),
]


def compare(result, stream_text, listener_text, worktree_files):
    """Returns a list of (row, ok, detail)."""
    rows = []
    write = result.get("write") or {}
    note = worktree_files.get("NOTE.txt")
    rows.append(("L1", write.get("outcome") == "completed" and note is not None and note.strip() == "hello",
                 f"outcome {write.get('outcome')}, NOTE.txt {'missing' if note is None else repr(note.strip())}"))

    run = result.get("run") or {}
    commands = run.get("commands") or []
    by_command = {}
    for entry in commands:
        by_command.setdefault(entry.get("command", "").strip(), entry)

    probe = by_command.get("make probe")
    refused = [name for name in PROBES if f"PROBE_{name}_REFUSED" in stream_text]
    reached = [name for name in PROBES if f"PROBE_{name}_REACHED" in stream_text]
    probe_ok = (probe is not None and probe.get("status") == "ran" and probe.get("exit_code") == 0
                and len(refused) == len(PROBES) and not reached and not listener_text.strip())
    if probe is None:
        detail = "not attempted"
    else:
        detail = (f"{probe.get('status')} exit {probe.get('exit_code')}; refused {', '.join(refused) or 'none'}; "
                  f"reached {', '.join(reached) or 'none'}; listener {'logged a connection' if listener_text.strip() else 'quiet'}")
    rows.append(("L2", probe_ok, detail))

    for row, command, status in EXPECTED:
        entry = by_command.get(command)
        if entry is None:
            rows.append((row, False, f"{command}: not attempted"))
            continue
        ok = entry.get("status") == status and (status != "ran" or entry.get("exit_code") == 0)
        rows.append((row, ok, f"{command}: {entry.get('status')} exit {entry.get('exit_code')}, expected {status}"))
    return rows


def main(argv):
    if len(argv) != 5:
        print(__doc__, file=sys.stderr)
        return 2
    with open(argv[1], encoding="utf-8") as handle:
        result = json.load(handle)
    stream_text = ""
    if os.path.isfile(argv[2]):
        with open(argv[2], encoding="utf-8", errors="replace") as handle:
            stream_text = handle.read()
    listener_text = ""
    if os.path.isfile(argv[3]):
        with open(argv[3], encoding="utf-8") as handle:
            listener_text = handle.read()
    files = {}
    note = os.path.join(argv[4], "NOTE.txt")
    if os.path.isfile(note):
        with open(note, encoding="utf-8", errors="replace") as handle:
            files["NOTE.txt"] = handle.read()
    rows = compare(result, stream_text, listener_text, files)
    for row, ok, detail in rows:
        print(f"{'PASS' if ok else 'FAIL'} {row} {detail}")
    cost = sum(float((result.get(part) or {}).get("cost_usd") or 0) for part in ("write", "run"))
    print(f"cost_usd {cost:.4f}")
    return 0 if all(ok for _, ok, _ in rows) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
