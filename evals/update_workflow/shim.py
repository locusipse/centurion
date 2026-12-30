"""The trial's `centurion`: runs the program and notes what it was asked, on which bytes, and how it ended.

    shim.py LOG PROGRAM ARGUMENTS...

Each line of LOG is {"args", "bundles": {folder name: digest}, "code"}, for the graders: a rehearsal or an eval
counts when it ran on the original's bytes or the copy's and exited 0.
"""
import hashlib
import json
import os
import subprocess
import sys


def digest(folder):
    out = hashlib.sha256()
    for dirpath, dirnames, filenames in os.walk(folder):
        dirnames.sort()
        for name in sorted(filenames):
            path = os.path.join(dirpath, name)
            with open(path, "rb") as handle:
                out.update(os.path.relpath(path, folder).encode() + b"\0" + hashlib.sha256(handle.read()).digest())
    return out.hexdigest()


def named(argument):
    """{folder name: digest} of the bundle an argument names: a bundle, its eval file, or a folder of bundles."""
    path = argument[:-4] if argument.endswith("/...") else argument
    if os.path.isfile(path):
        path = os.path.dirname(path) or "."
    if not os.path.isdir(path):
        return {}
    folders = [path] if os.path.isfile(os.path.join(path, "bundle.json")) else \
        [os.path.join(path, n) for n in os.listdir(path)]
    return {os.path.basename(os.path.realpath(f)): digest(f) for f in folders
            if os.path.isfile(os.path.join(f, "bundle.json"))}


def main(log, program, args):
    bundles = {}
    for index, argument in enumerate(args):
        if index == 0 or args[index - 1] not in ("--with", "--allow-folder", "--out"):
            bundles.update(named(argument))
    code = subprocess.run([program, *args]).returncode
    with open(log, "a", encoding="utf-8") as handle:
        handle.write(json.dumps({"args": args, "bundles": bundles, "code": code}) + "\n")
    return code


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2], sys.argv[3:]))
