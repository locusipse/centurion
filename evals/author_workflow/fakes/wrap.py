"""A stand-in for `claude` or `codex` that picks the scenario of each call by its order.

    wrap.py claude|codex ARGS...

It runs the repository's fake (`src/host/testdata/fake-claude` or `fake-codex`) with a scenario marker appended to the
call's prompt, so a candidate workflow's prompts need no markers. The marker comes from the trial's script, a JSON
object that maps a vendor to the list of markers of its calls in order, and from nothing else:

    FAKE_SCRIPT   the script file; without it every call gets `ok-text`
    FAKE_STATE    a folder for the call counters; required with FAKE_SCRIPT

A call past the end of its vendor's list fails with exit status 3 before the fake runs, and is counted, so a
candidate that makes more calls than the case's script has is visible. Calls that are not model calls pass through
untouched: `--version`, a model turn read from stdin, and every `codex` command but `exec`.
"""
import fcntl
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
DEFAULT_MARKER = "ok-text"


def real(vendor):
    return os.path.join(ROOT, "src", "host", "testdata", "fake-" + vendor)


def is_model_call(vendor, args):
    if vendor == "claude":
        return "--" in args and args[-1] != "--"
    return bool(args) and args[0] == "exec"


def next_marker(vendor, script_path, state):
    """The marker of this call and its place in the vendor's order (counted from 0)."""
    if not script_path:
        return DEFAULT_MARKER, 0
    os.makedirs(state, exist_ok=True)
    with open(os.path.join(state, vendor + ".count"), "a+") as counter:
        fcntl.flock(counter, fcntl.LOCK_EX)
        counter.seek(0)
        seen = int(counter.read().strip() or "0")
        counter.seek(0)
        counter.truncate()
        counter.write(str(seen + 1))
        counter.flush()
        fcntl.flock(counter, fcntl.LOCK_UN)
    with open(script_path, encoding="utf-8") as handle:
        markers = json.load(handle).get(vendor, [])
    return (markers[seen] if seen < len(markers) else None), seen


def main(argv):
    vendor, args = argv[0], argv[1:]
    if not is_model_call(vendor, args):
        os.execv(real(vendor), [real(vendor)] + args)
    marker, seen = next_marker(vendor, os.environ.get("FAKE_SCRIPT"), os.environ.get("FAKE_STATE", ""))
    if marker is None:
        sys.stderr.write("the script has no scenario for %s call %d\n" % (vendor, seen + 1))
        return 3
    args[-1] = args[-1] + "\n" + marker
    os.execv(real(vendor), [real(vendor)] + args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
