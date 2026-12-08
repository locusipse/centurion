#!/usr/bin/env python3
"""Worker-side wrapper for an explicitly approved line-oriented output feed."""
import argparse
from collections import deque
import json
import os
from pathlib import Path
import re
import selectors
import subprocess
import sys
import tempfile

MAX_LINE = 4096
WINDOW = 128


class Journal:
    def __init__(self, args):
        ids = (args.run, args.activity, args.attempt)
        if not all(re.fullmatch(r"[A-Za-z0-9_-]{1,128}", value) for value in ids):
            raise ValueError("invalid call identity")
        if not 0 <= args.position <= 2**53-1:
            raise ValueError("invalid call position")
        self.path = args.directory / f"{args.run}.{args.attempt}.{args.position}.output.json"
        self.header = dict(version=1, run=args.run, activity=args.activity, attempt=args.attempt, position=args.position)
        self.rows = deque(maxlen=WINDOW)
        self.sequence = 0
        # A new writer can never reset an earlier call's cursor.
        self.flush(False, first=True)

    def flush(self, closed, first=False):
        data = dict(self.header, closed=closed, rows=list(self.rows))
        with tempfile.NamedTemporaryFile(mode="w", dir=self.path.parent, delete=False) as staged:
            try:
                json.dump(data, staged, separators=(",", ":"))
                staged.close()
                if first:
                    os.link(staged.name, self.path)
                else:
                    os.replace(staged.name, self.path)
            finally:
                Path(staged.name).unlink(missing_ok=True)

    def line(self, channel, approved):
        self.sequence += 1
        row = dict(sequence=self.sequence, source=channel)
        if approved is not None:
            row["text"] = approved
        self.rows.append(row)
        self.flush(False)


def pump(process, journal, allowed):
    with selectors.DefaultSelector() as poll:
        for pipe, name in [(process.stdout, "stdout"), (process.stderr, "stderr")]:
            poll.register(pipe, selectors.EVENT_READ, (name, bytearray()))
        overflow = set()
        while poll.get_map():
            for key, _ in poll.select():
                name, pending = key.data
                data = os.read(key.fd, MAX_LINE)
                parts = data.split(b"\n")
                for i, part in enumerate(parts):
                    if len(part) + len(pending) > MAX_LINE:
                        overflow.add(name)
                    elif name not in overflow:
                        pending.extend(part)
                    if i < len(parts)-1 or (not data and (pending or name in overflow)):
                        text = allowed.get(bytes(pending)) if name not in overflow else None
                        journal.line(name, text)
                        if text is not None:
                            print(text, file=sys.stdout if name == "stdout" else sys.stderr, flush=True)
                        pending.clear()
                        overflow.discard(name)
                if not data:
                    poll.unregister(key.fileobj)
                    key.fileobj.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, required=True)
    for key in ("run", "activity", "attempt"):
        parser.add_argument("--" + key, required=True)
    parser.add_argument("--position", type=int, required=True)
    parser.add_argument("--allow-line", action="append", default=[])
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command or args.command[0] != "--" or len(args.command) < 2:
        parser.error("supply -- followed by the worker-selected command")
    os.umask(0o077)
    allowed = {text.encode():text for text in args.allow_line}
    journal = Journal(args)
    try:
        with subprocess.Popen(args.command[1:], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
            try:
                pump(child, journal, allowed)
                status = child.wait()
                return status if status >= 0 else 128-status
            finally:
                if child.poll() is None:
                    child.kill()
    finally:
        journal.flush(True)


if __name__ == "__main__":
    sys.exit(main())
